/* srv_sync.h — device auth, world registry, and the push/pull sync surface
   (spec §10). Handlers are registered in srv_main.c's ROUTES[]; SrvApp is
   opaque here — accessed via the srv_app_* accessors below. */
#ifndef SRV_SYNC_H
#define SRV_SYNC_H
#include "srv_db.h"
#include "json.h"
struct mg_connection;
typedef struct SrvApp SrvApp;   /* defined in srv_main.c; srv_sync sees it opaquely
                                   via accessor below */
SrvDb *srv_app_db(void *app);   /* implemented in srv_main.c: &((SrvApp*)app)->db */

/* Throttle key accessor: wraps the static throttle_key() in srv_main.c so
   srv_sync.c can apply the same loopback-XFF keying to device auth. */
void srv_app_throttle_key(struct mg_connection *c, char *out, size_t cap);

int h_auth_device(struct mg_connection *c, void *app);  /* POST /auth/device */
int h_worlds     (struct mg_connection *c, void *app);  /* POST /worlds */
int h_sync_push  (struct mg_connection *c, void *app);  /* POST /sync/push  (Task 5) */
int h_sync_pull  (struct mg_connection *c, void *app);  /* GET  /sync/pull  (Task 5) */

/* exported for srv_sync_test: 1 iff an ops[] element passes all cap/format rules */
int sync_op_valid(const JsonValue *op);

#endif /* SRV_SYNC_H */
