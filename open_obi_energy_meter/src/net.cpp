#include "net.h"

#include <WiFi.h>
#include <esp_netif.h>
#include <esp_sntp.h>
#include <lwip/ip_addr.h>
#include <lwip/ip6_addr.h>
#include <lwip/netdb.h>
#include <lwip/sockets.h>
#include <stdlib.h>
#include <time.h>

// IDF 6.x dropped this setter; there CONFIG_LWIP_IPV6_AUTOCONFIG enables it by default.
extern "C" esp_err_t esp_netif_set_ip6_autoconfig_enabled(esp_netif_t *, esp_ip6_addr_type_t) __attribute__((weak));

#ifndef CONFIG_LWIP_IPV6_NUM_ADDRESSES
#define CONFIG_LWIP_IPV6_NUM_ADDRESSES 8
#endif

static bool s_begun = false;

static void enable_ip6_autoconfig(esp_netif_t *netif) {
  if (!netif) {
    return;
  }
  if (esp_netif_set_ip6_autoconfig_enabled) {
    esp_netif_set_ip6_autoconfig_enabled(netif, ESP_IP6_ADDR_IS_GLOBAL);
    esp_netif_set_ip6_autoconfig_enabled(netif, ESP_IP6_ADDR_IS_UNIQUE_LOCAL);
  }
}

static void on_wifi_event(arduino_event_id_t event) {
  if (event == ARDUINO_EVENT_WIFI_STA_CONNECTED) {
    enable_ip6_autoconfig(WiFi.STA.netif());
  }
}

void net_begin() {
  if (s_begun) {
    return;
  }
  s_begun = true;
  WiFi.onEvent(on_wifi_event, ARDUINO_EVENT_WIFI_STA_CONNECTED);
  WiFi.onEvent(on_wifi_event, ARDUINO_EVENT_WIFI_STA_GOT_IP);
  WiFi.onEvent(on_wifi_event, ARDUINO_EVENT_WIFI_STA_LOST_IP);
  WiFi.onEvent(on_wifi_event, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  WiFi.onEvent(on_wifi_event, ARDUINO_EVENT_WIFI_STA_GOT_IP6);
  WiFi.enableIPv6(true);
}

bool net_connect(const char *ssid, const char *pass) {
  if (!ssid || !ssid[0]) {
    return false;
  }
  WiFi.enableIPv6(true);
  return WiFi.begin(ssid, pass) != WL_CONNECT_FAILED;
}

bool net_connect_saved() {
  WiFi.enableIPv6(true);
  return WiFi.begin() != WL_CONNECT_FAILED;
}

bool net_has_ipv4() {
  return WiFi.STA.hasIP();
}

bool net_has_ipv6_linklocal() {
  return WiFi.STA.hasLinkLocalIPv6();
}

bool net_has_ipv6_global() {
  return WiFi.STA.hasGlobalIPv6();
}

// NetworkInterface ignores ULA addresses (fc00::/7); walk the netif table and classify with
// esp_netif_ip6_get_addr_type().
static bool ipv6_ula(esp_ip6_addr_t *out = nullptr) {
  if (!WiFi.STA.connected()) {
    return false;
  }
  esp_netif_t *netif = WiFi.STA.netif();
  if (!netif) {
    return false;
  }
  esp_ip6_addr_t addrs[CONFIG_LWIP_IPV6_NUM_ADDRESSES];
  int n = esp_netif_get_all_ip6(netif, addrs);
  for (int i = 0; i < n; i++) {
    if (esp_netif_ip6_get_addr_type(&addrs[i]) == ESP_IP6_ADDR_IS_UNIQUE_LOCAL) {
      if (out) *out = addrs[i];
      return true;
    }
  }
  return false;
}

bool net_has_ipv6_ula() {
  return ipv6_ula();
}

static bool has_usable_ipv6() {
  return net_has_ipv6_global() || net_has_ipv6_ula();
}

bool net_up() {
  // Require IPv4 or routable IPv6 (global/ULA); link-local alone must not hide setup-AP recovery.
  return WiFi.STA.connected() && (net_has_ipv4() || has_usable_ipv6());
}

String net_ipv4() {
  if (!net_has_ipv4()) {
    return String();
  }
  IPAddress ip = WiFi.STA.localIP();
  if ((uint32_t)ip == 0) {
    return String();
  }
  return ip.toString();
}

String net_ipv6_linklocal() {
  if (!net_has_ipv6_linklocal()) {
    return String();
  }
  return WiFi.STA.linkLocalIPv6().toString();
}

String net_ipv6_global() {
  if (!net_has_ipv6_global()) {
    return String();
  }
  return WiFi.STA.globalIPv6().toString();
}

String net_ipv6_ula() {
  esp_ip6_addr_t addr;
  if (!ipv6_ula(&addr)) {
    return String();
  }
  return IPAddress(IPv6, (const uint8_t *)addr.addr, addr.zone).toString();
}

String net_primary_address() {
  String addr = net_ipv4();
  if (addr.length()) {
    return addr;
  }
  addr = net_ipv6_ula();
  if (addr.length()) {
    return addr;
  }
  addr = net_ipv6_global();
  if (addr.length()) {
    return addr;
  }
  return net_ipv6_linklocal();
}

String net_url_host() {
  String addr = net_ipv4();
  if (addr.length()) {
    return addr;
  }
  addr = net_ipv6_ula();
  if (!addr.length()) {
    addr = net_ipv6_global();
  }
  if (!addr.length()) {
    addr = net_ipv6_linklocal();
  }
  if (!addr.length()) {
    return String();
  }
  return "[" + addr + "]";
}

static uint32_t remaining_timeout(uint32_t started, uint32_t budget, int attempts_left) {
  uint32_t elapsed = millis() - started;
  if (elapsed >= budget) {
    return 0;
  }
  uint32_t remaining = budget - elapsed;
  if (attempts_left > 1) {
    uint32_t share = remaining / (uint32_t)attempts_left;
    return share > 2000 ? 2000 : share;
  }
  return remaining;
}

static IPAddress addr_from(const struct addrinfo *ai) {
  if (ai->ai_family == AF_INET6) {
    const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)ai->ai_addr;
    return IPAddress(IPv6, sin6->sin6_addr.s6_addr, (uint8_t)sin6->sin6_scope_id);
  }
  const struct sockaddr_in *sin = (const struct sockaddr_in *)ai->ai_addr;
  return IPAddress(sin->sin_addr.s_addr);
}

static bool resolve_family(const char *host, int family, IPAddress &out) {
  struct addrinfo hints = {};
  hints.ai_family = family;
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo *res = nullptr;
  if (lwip_getaddrinfo(host, "0", &hints, &res) != 0 || !res) {
    return false;
  }
  bool ok = false;
  for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
    if (ai->ai_family == family) {
      out = addr_from(ai);
      ok = true;
      break;
    }
  }
  lwip_freeaddrinfo(res);
  return ok;
}

template <typename Fn>
static bool try_resolved(const char *host, int family, bool allow4, bool allow6, String &error, Fn attempt) {
  if (!host || !host[0]) {
    error = "no host";
    return false;
  }

  IPAddress literal;
  if (literal.fromString(host)) {
    if (family == AF_INET && literal.type() != IPv4) {
      error = String("IPv4 required for ") + host;
      return false;
    }
    if (family == AF_INET6 && literal.type() != IPv6) {
      error = String("IPv6 required for ") + host;
      return false;
    }
    if ((literal.type() == IPv4 && !allow4) || (literal.type() == IPv6 && !allow6)) {
      error = String(literal.type() == IPv4 ? "IPv4" : "IPv6") + " unavailable for " + host;
      return false;
    }
    return attempt(literal, 1);
  }

  // CONFIG_LWIP_DNS_MAX_HOST_IP=1 makes an AF_UNSPEC query hide AAAA when an A record exists, so query
  // each usable family explicitly (IPv4 first, with budget kept for the IPv6 fallback).
  int candidates = 0;
  if (family != AF_INET6 && allow4) candidates++;
  if (family != AF_INET && allow6) candidates++;
  bool resolved = false;
  IPAddress addr;
  if (family != AF_INET6 && allow4) {
    if (resolve_family(host, AF_INET, addr)) {
      resolved = true;
      if (attempt(addr, candidates)) return true;
    }
    candidates--;
  }
  if (family != AF_INET && allow6) {
    if (resolve_family(host, AF_INET6, addr)) {
      resolved = true;
      if (attempt(addr, candidates)) return true;
    }
    candidates--;
  }
  if (!resolved) {
    error = String("DNS failed for ") + host;
  }
  return false;
}

static void tcp_failure(NetworkClient &c, const IPAddress &ip, uint16_t port, const char *prefix, String &error) {
  c.stop();
  c.clear();
  error = String(prefix) + (ip.type() == IPv6 ? "IPv6 " : "IPv4 ") + ip.toString() + ":" + String((unsigned)port) + " connect failed";
}

bool net_connect_tcp(NetworkClient &c, const char *host, uint16_t port, uint32_t timeout_ms, String *errorOut) {
  String error;
  const uint32_t started = millis();
  const uint32_t budget = timeout_ms ? timeout_ms : 500;
  const bool allow4 = net_has_ipv4();
  const bool allow6 = has_usable_ipv6();

  bool ok = try_resolved(host, AF_UNSPEC, allow4, allow6, error, [&](const IPAddress &ip, int attempts_left) {
    const uint32_t timeout = remaining_timeout(started, budget, attempts_left);
    if (!timeout) {
      error = "connect timeout";
      return false;
    }
    if (c.connect(ip, port, (int32_t)timeout) == 1) {
      error = "";
      c.setConnectionTimeout(budget);   // connect() overwrites it with the attempt timeout
      return true;
    }
    tcp_failure(c, ip, port, "", error);
    return false;
  });
  if (!ok && !error.length()) {
    error = "connect failed";
  }
  if (errorOut) *errorOut = error;
  return ok;
}

bool net_connect_tcp4(NetworkClient &c, const char *host, uint16_t port, uint32_t timeout_ms, String *errorOut) {
  String error;
  const uint32_t started = millis();
  const uint32_t budget = timeout_ms ? timeout_ms : 500;

  bool ok = try_resolved(host, AF_INET, net_has_ipv4(), false, error, [&](const IPAddress &ip, int attempts_left) {
    const uint32_t timeout = remaining_timeout(started, budget, attempts_left);
    if (!timeout) {
      error = "connect timeout";
      return false;
    }
    if (c.connect(ip, port, (int32_t)timeout) == 1) {
      error = "";
      c.setConnectionTimeout(budget);
      return true;
    }
    tcp_failure(c, ip, port, "", error);
    return false;
  });
  if (!ok && !error.length()) {
    error = "connect failed";
  }
  if (errorOut) *errorOut = error;
  return ok;
}

bool net_connect_tls(
  NetworkClientSecure &c, const char *host, uint16_t port, uint32_t timeout_ms, const char *ca, bool insecure,
  String *errorOut
) {
  String error;
  const bool have_ca = ca && ca[0];
  if (have_ca) {
    c.setCACert(ca);
  } else if (insecure) {
    c.setInsecure();
  }

  const uint32_t started = millis();
  const uint32_t budget = timeout_ms ? timeout_ms : 500;
  const bool allow4 = net_has_ipv4();
  const bool allow6 = has_usable_ipv6();

  bool ok = try_resolved(host, AF_UNSPEC, allow4, allow6, error, [&](const IPAddress &ip, int attempts_left) {
    const uint32_t timeout = remaining_timeout(started, budget, attempts_left);
    if (!timeout) {
      error = "TLS connect timeout";
      return false;
    }
    c.setConnectionTimeout(timeout);
    c.setTimeout(timeout);
    if (c.connect(ip, port, host, have_ca ? ca : nullptr, nullptr, nullptr) == 1) {
      error = "";
      c.setConnectionTimeout(budget);   // keep the configured read/write timeout after connecting
      c.setTimeout(budget);
      return true;
    }
    tcp_failure(c, ip, port, "TLS ", error);
    return false;
  });
  if (!ok && !error.length()) {
    error = "TLS connect failed";
  }
  if (errorOut) *errorOut = error;
  return ok;
}

static bool ntp_resolve(const char *server, IPAddress &out) {
  if (!server || !server[0]) {
    return false;
  }
  IPAddress literal;
  if (literal.fromString(server)) {
    out = literal;
    return true;
  }
  if (net_has_ipv4() && resolve_family(server, AF_INET, out)) {
    return true;
  }
  if (has_usable_ipv6() && resolve_family(server, AF_INET6, out)) {
    return true;
  }
  return false;
}

static void set_sntp_server_ip(IPAddress ip) {
  ip_addr_t addr;
  memset(&addr, 0, sizeof(addr));
  if (ip.type() == IPv6) {
    addr.type = IPADDR_TYPE_V6;
    memcpy(addr.u_addr.ip6.addr, &ip[0], 16);
    ip6_addr_set_zone(&addr.u_addr.ip6, ip.zone());
  } else {
    addr.type = IPADDR_TYPE_V4;
    addr.u_addr.ip4.addr = (uint32_t)ip;
  }
  esp_sntp_setserver(0, &addr);
}

void net_sync_ntp(const char *tz, const char *server) {
  IPAddress ip;
  const bool have_server = server && server[0];
  IPAddress literal;
  bool have_ip = have_server && literal.fromString(server);
  if (have_ip) {
    ip = literal;
  } else if (have_server && !net_has_ipv4()) {
    // IPv6-only: resolve AAAA here (lwIP SNTP is IPv4-first); on IPv4 leave DNS to lwIP to avoid blocking webTask.
    have_ip = ntp_resolve(server, ip);
  }

  // Do NOT wrap in LOCK_TCPIP_CORE(): esp_sntp_* already lock the lwIP core and would self-deadlock.
  if (esp_sntp_enabled()) {
    esp_sntp_stop();
  }
  esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);

  if (have_ip) {
    set_sntp_server_ip(ip);
  } else if (have_server) {
    esp_sntp_setservername(0, server);
  }
  esp_sntp_setservername(1, "pool.ntp.org");
  esp_sntp_setservername(2, "time.nist.gov");
  esp_sntp_init();

  setenv("TZ", tz, 1);
  tzset();
}
