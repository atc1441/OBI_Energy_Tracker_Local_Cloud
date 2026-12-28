#pragma once

#include <Arduino.h>
#include <NetworkClient.h>
#include <NetworkClientSecure.h>

void net_begin();
bool net_connect(const char *ssid, const char *pass);
bool net_connect_saved();
bool net_up();
bool net_has_ipv4();
bool net_has_ipv6_linklocal();
bool net_has_ipv6_global();
bool net_has_ipv6_ula();
String net_ipv4();
String net_ipv6_linklocal();
String net_ipv6_global();
String net_ipv6_ula();
String net_primary_address();
String net_url_host();
bool net_connect_tcp(NetworkClient &c, const char *host, uint16_t port, uint32_t timeout_ms, String *error = nullptr);
bool net_connect_tcp4(NetworkClient &c, const char *host, uint16_t port, uint32_t timeout_ms, String *error = nullptr);
bool net_connect_tls(
  NetworkClientSecure &c, const char *host, uint16_t port, uint32_t timeout_ms, const char *ca, bool insecure,
  String *error = nullptr
);
void net_sync_ntp(const char *tz, const char *server);
