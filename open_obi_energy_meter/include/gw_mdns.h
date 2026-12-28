// gw_mdns.h — always-on gateway mDNS (<name>.local, _http._tcp); EcoTracker delegates on top.
#pragma once
#include <Arduino.h>

void     gw_mdns_service(bool wifiUp, const char *gwName);   // reconcile responder host/IP/name; call from the web loop
bool     gw_mdns_up();                                       // responder currently running
uint32_t gw_mdns_generation();                               // changes whenever the responder restarts
String   gw_mdns_host();                                     // derived hostname without ".local"
bool     gw_mdns_delegate_host(const char *host);            // add an extra hostname pointing at this device
