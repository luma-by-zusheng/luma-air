#include "air_access.h"
#include "air_network.h"
#include <stdio.h>
#include <string.h>

bool air_access_same_origin(httpd_req_t *req)
{
    char host[64], ip[16], expected[80], origin[80];
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK) return false;
    air_network_get_ip(ip, sizeof(ip));
    char *port = strchr(host, ':');
    if (port) { if (strcmp(port, ":80")) return false; *port = 0; }
    if (strcmp(host, "192.168.4.1") && (!ip[0] || strcmp(host, ip))) return false;
    size_t length = httpd_req_get_hdr_value_len(req, "Origin");
    if (!length) return true; /* USB tools and same-network clients may omit Origin. */
    if (httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) != ESP_OK) return false;
    snprintf(expected, sizeof(expected), "http://%s%s", host, port ? ":80" : "");
    return strcmp(origin, expected) == 0;
}
