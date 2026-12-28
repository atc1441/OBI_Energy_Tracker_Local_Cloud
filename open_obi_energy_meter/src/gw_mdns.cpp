#include "gw_mdns.h"
#include "net.h"
#include <ESPmDNS.h>
#include <WiFi.h>
#include <esp_mac.h>
#include <esp_netif.h>
#include <mdns.h>
#include <stdlib.h>

#ifndef CONFIG_LWIP_IPV6_NUM_ADDRESSES
#define CONFIG_LWIP_IPV6_NUM_ADDRESSES 8
#endif

static bool     s_up = false;
static uint32_t s_gen = 0;
static String   s_key;
static String   s_name;
static String   s_host;
static String   s_pubHost;   // currently delegated public hostname
static String   s_pubInst;   // its _http._tcp instance name

static const char *gwId() {   // last 3 MAC bytes, lowercase hex — same id used by MQTT/HA discovery
  static char id[8];
  if (!id[0]) {
    uint8_t m[6]; esp_read_mac(m, ESP_MAC_WIFI_STA);
    snprintf(id, sizeof id, "%02x%02x%02x", m[3], m[4], m[5]);
  }
  return id;
}

// DNS label from the display name (umlauts transliterated, max 63 chars); falls back to obi-gateway-<id>.
static String deriveHost(const char *gwName) {
  String out;
  auto dash = [&]() {
    if (out.length() && out.charAt(out.length() - 1) != '-') out += '-';
  };
  if (gwName && gwName[0]) {
    const unsigned char *p = (const unsigned char *)gwName;
    while (*p) {
      if (*p < 0x80) {
        unsigned char c = *p++;
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out += (char)c;
        else dash();
      } else {
        if (p[0] == 0xC3 && p[1]) {   // ä ö ü Ä Ö Ü ß in UTF-8
          unsigned char u = p[1];
          if (u == 0xA4 || u == 0x84) { out += "ae"; p += 2; continue; }
          if (u == 0xB6 || u == 0x96) { out += "oe"; p += 2; continue; }
          if (u == 0xBC || u == 0x9C) { out += "ue"; p += 2; continue; }
          if (u == 0x9F) { out += "ss"; p += 2; continue; }
        }
        dash();
        p++;
        while ((*p & 0xC0) == 0x80) p++;
      }
    }
  }
  while (out.length() && out.charAt(out.length() - 1) == '-') out.remove(out.length() - 1);
  if (!out.length()) {
    out = "obi-gateway-";
    out += gwId();
  }
  if (out.length() > 63) {
    out.remove(63);
    while (out.length() && out.charAt(out.length() - 1) == '-') out.remove(out.length() - 1);
  }
  return out;
}

static String instanceName(const char *gwName) {
  String n = gwName ? gwName : "";
  n.trim();
  if (!n.length()) {
    n = "OBI Gateway ";
    n += gwId();
  }
  if (n.length() > 63) n.remove(63);
  return n;
}

// Internal primary hostname; ESP-IDF publishes link-local fe80:: for it, so the public host is
// delegated with routable addresses only.
static const char *internalHost() {
  static char h[32];
  if (!h[0]) snprintf(h, sizeof h, "obi-raw-%s", gwId());
  return h;
}

static void stopResponder() {
  bool wasUp = s_up;
  if (wasUp) { MDNS.end(); s_gen++; }
  s_up = false; s_key = ""; s_pubHost = ""; s_pubInst = "";
  if (wasUp) Serial.println("[mdns] responder stopped");
}

static mdns_ip_addr_t *currentAddresses() {
  esp_netif_t *netif = WiFi.STA.netif();
  if (!netif) return nullptr;
  mdns_ip_addr_t *head = nullptr, **tail = &head;
  auto add = [&](const esp_ip_addr_t &a) {
    mdns_ip_addr_t *n = (mdns_ip_addr_t *)calloc(1, sizeof(mdns_ip_addr_t));
    if (!n) return;
    n->addr = a; *tail = n; tail = &n->next;
  };
  esp_netif_ip_info_t info;
  if (esp_netif_get_ip_info(netif, &info) == ESP_OK && info.ip.addr) {
    esp_ip_addr_t a = {};
    a.type = ESP_IPADDR_TYPE_V4;
    a.u_addr.ip4.addr = info.ip.addr;
    add(a);
  }
  esp_ip6_addr_t addrs[CONFIG_LWIP_IPV6_NUM_ADDRESSES];
  int n = esp_netif_get_all_ip6(netif, addrs);
  bool haveRoutable6 = false;
  for (int i = 0; i < n; i++)
    if (esp_netif_ip6_get_addr_type(&addrs[i]) != ESP_IP6_ADDR_IS_LINK_LOCAL) { haveRoutable6 = true; break; }
  for (int i = 0; i < n; i++) {
    bool linkLocal = esp_netif_ip6_get_addr_type(&addrs[i]) == ESP_IP6_ADDR_IS_LINK_LOCAL;
    // Link-local only as fallback; it can shadow a usable ULA/global address in IPv6-only clients.
    if (linkLocal && haveRoutable6) continue;
    esp_ip_addr_t a = {};
    a.type = ESP_IPADDR_TYPE_V6;
    memcpy(a.u_addr.ip6.addr, addrs[i].addr, sizeof a.u_addr.ip6.addr);
    a.u_addr.ip6.zone = addrs[i].zone;
    add(a);
  }
  return head;
}

static bool addPublicService(const String &host, const String &inst) {
  if (!gw_mdns_delegate_host(host.c_str())) {
    Serial.printf("[mdns] could not register host %s\n", host.c_str());
    return false;
  }
  if (mdns_service_add_for_host(inst.c_str(), "_http", "_tcp", host.c_str(), 80, nullptr, 0) != ESP_OK) {
    mdns_delegate_hostname_remove(host.c_str());
    Serial.println("[mdns] _http._tcp add FAILED");
    return false;
  }
  s_pubHost = host; s_pubInst = inst;
  return true;
}

static void removePublicService() {
  if (s_up && s_pubHost.length()) mdns_delegate_hostname_remove(s_pubHost.c_str());
  s_pubHost = ""; s_pubInst = "";
}

void gw_mdns_service(bool wifiUp, const char *gwName) {
  s_name = gwName ? gwName : "";
  s_host = deriveHost(s_name.c_str());
  if (!wifiUp) { stopResponder(); return; }
  String primary = net_primary_address();
  if (!primary.length()) { stopResponder(); return; }
  String inst = instanceName(gwName);
  String key = net_ipv4() + "|" + net_ipv6_global() + "|" + net_ipv6_ula();
  if (s_up && key == s_key) {
    if (s_host == s_pubHost && inst == s_pubInst) return;
    removePublicService();
    if (addPublicService(s_host, inst))
      Serial.printf("[mdns] advertising http://%s.local/ on %s\n", s_host.c_str(), primary.c_str());
    return;
  }
  stopResponder();
  if (!MDNS.begin(internalHost())) { Serial.println("[mdns] start FAILED"); return; }
  s_up = true; s_key = key; s_gen++;
  if (addPublicService(s_host, inst))
    Serial.printf("[mdns] advertising http://%s.local/ on %s\n", s_host.c_str(), primary.c_str());
}

bool gw_mdns_up() { return s_up; }
uint32_t gw_mdns_generation() { return s_gen; }
String gw_mdns_host() {
  if (!s_host.length()) s_host = deriveHost(s_name.c_str());
  return s_host;
}

bool gw_mdns_delegate_host(const char *host) {
  if (!s_up || !host || !host[0]) return false;
  if (!strcasecmp(host, internalHost())) return false;
  if (s_pubHost.length() && !strcasecmp(host, s_pubHost.c_str())) return true;
  mdns_ip_addr_t *addrs = currentAddresses();
  if (!addrs) return false;
  esp_err_t err = mdns_delegate_hostname_add(host, addrs);
  while (addrs) {
    mdns_ip_addr_t *next = addrs->next;
    free(addrs);
    addrs = next;
  }
  return err == ESP_OK;
}
