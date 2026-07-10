/* srv_net.h — a pre-flight port-availability probe. Platform glue (BSD
   sockets: getaddrinfo/connect), so this TU is c89check-EXEMPT like
   srv_rand.c — the BSD socket headers don't survive -std=c89 -pedantic-errors.
   The interface here is plain C89. */
#ifndef SRV_NET_H
#define SRV_NET_H

/* Is something already listening on hostport ("host:port" or a bare "port",
   loopback assumed when the host is omitted)? Returns 1 if a TCP connection
   to it succeeds (a live listener), 0 if refused/unknown. Used to REFUSE a
   silent co-bind: on macOS, CivetWeb's SO_REUSEADDR lets a second listener
   share a port already in use, so mg_start would succeed and requests would
   split across both servers. This probe catches that before boot.

   Note: a microscopic race exists between the probe and the real bind — this
   is a startup sanity check for the common "my other server is still running"
   case, not a concurrency guard. */
int srv_port_in_use(const char *hostport);

#endif /* SRV_NET_H */
