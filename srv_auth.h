/* srv_auth.h — users (PBKDF2-HMAC-SHA256), opaque bearer sessions (tokens
   stored SHA-256-hashed, spec §7), and the per-IP login throttle (spec §9).
   The OAuth grant machinery of sub-project 4 will grow here beside sessions.
   Timing rules: the KDF never runs under the write lock, and an unknown user
   still pays one KDF so name discovery can't ride on response time. */
#ifndef SRV_AUTH_H
#define SRV_AUTH_H

#include "srv_db.h"
#include "sol_base.h"

#define SRV_TOKEN_CHARS 43          /* 32 random bytes, base64url unpadded */
#define SRV_PBKDF2_ITERS 600000u    /* interim KDF strength; Argon2 is the
                                       documented upgrade path (spec §11) */

int  srv_auth_user_create(SrvDb *db, const char *name, const char *password);
int  srv_auth_user_create_iters(SrvDb *db, const char *name,
                                const char *password, sol_u32 iters);

long srv_auth_login(SrvDb *db, const char *name, const char *password,
                    char token_out[SRV_TOKEN_CHARS + 1]);
long srv_auth_session_user(SrvDb *db, const char *token);
void srv_auth_logout(SrvDb *db, const char *token);

int  srv_auth_throttle_ok   (SrvDb *db, const char *ip);
void srv_auth_throttle_fail (SrvDb *db, const char *ip);
void srv_auth_throttle_clear(SrvDb *db, const char *ip);

/* Device tokens (spec §10): long-lived bearer tokens for the app's sync,
   bound to (user, machine tag), revocable per device, distinct from web
   sessions. Same opaque-hashed-token scheme. Return contract (also now
   srv_auth_login's): >0 uid, 0 bad credentials, -1 internal error. */
long srv_auth_device_create(SrvDb *db, const char *user, const char *pass,
                            const char *machine, const char *name,
                            char token_out[SRV_TOKEN_CHARS + 1]);
long srv_auth_device_user(SrvDb *db, const char *token, char machine_out[64]);

/* Housekeeping: drop expired sessions + lapsed login_attempts rows. Called
   at server boot and after each successful device auth. */
void srv_auth_sweep(SrvDb *db);

/* Reusable opaque-token primitives (shared by sessions, device tokens, and
   the OAuth grant machinery). Mint: token_out gets 43 base64url chars + NUL,
   hash_out gets its 32-byte SHA-256 (store the hash, hand out the token).
   Hash: recompute a presented token's hash for a by-hash lookup; returns 0 on
   the expected length, -1 otherwise. */
void srv_token_mint(char token_out[SRV_TOKEN_CHARS + 1], unsigned char hash_out[32]);
int  srv_token_hash(const char *token, unsigned char hash_out[32]);

#endif /* SRV_AUTH_H */
