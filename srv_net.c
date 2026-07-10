/* srv_net.c — see srv_net.h. c89check-exempt platform seam. */

#include "srv_net.h"

#include <string.h>
#include <sys/socket.h>
#include <netdb.h>
#include <unistd.h>

int srv_port_in_use(const char *hostport) {
    char host[256];
    const char *port;
    const char *colon;
    struct addrinfo hints, *res, *ai;
    int in_use = 0;

    /* Split on the LAST ':' so an omitted host defaults to loopback. Callers
       always pass a local bind address, so connect() returns immediately
       (success = occupied, ECONNREFUSED = free) with no risk of a hang. */
    colon = strrchr(hostport, ':');
    if (colon) {
        size_t hlen = (size_t)(colon - hostport);
        if (hlen >= sizeof host) hlen = sizeof host - 1;
        memcpy(host, hostport, hlen);
        host[hlen] = 0;
        port = colon + 1;
    } else {
        strcpy(host, "127.0.0.1");
        port = hostport;
    }
    if (host[0] == 0) strcpy(host, "127.0.0.1");   /* ":8080" -> loopback */

    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &res) != 0) return 0;

    for (ai = res; ai != NULL; ai = ai->ai_next) {
        int s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s < 0) continue;
        if (connect(s, ai->ai_addr, ai->ai_addrlen) == 0) {
            in_use = 1;
            close(s);
            break;
        }
        close(s);
    }
    freeaddrinfo(res);
    return in_use;
}
