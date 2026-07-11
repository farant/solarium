/* pkce.h — PKCE S256 verification (RFC 7636). Pure; domain-free (reusable
   OAuth core). Depends only on sha256 + base64url. */
#ifndef PKCE_H
#define PKCE_H

/* 1 iff base64url(sha256(verifier)) equals challenge, compared in constant
   time; 0 otherwise (including NULLs and out-of-range lengths). The verifier
   must be 43..128 chars (RFC 7636 §4.1); an S256 challenge is always 43. */
int pkce_s256_verify(const char *verifier, const char *challenge);

#endif /* PKCE_H */
