/* pkce.c — see pkce.h. */
#include "pkce.h"
#include "sha256.h"
#include "b64.h"

#include <string.h>

int pkce_s256_verify(const char *verifier, const char *challenge) {
    unsigned char digest[32];
    char computed[B64URL_ENC_MAX(32)];   /* 45: 43 chars + NUL, rounded */
    size_t vlen;

    if (!verifier || !challenge) return 0;
    vlen = strlen(verifier);
    if (vlen < 43 || vlen > 128) return 0;
    if (strlen(challenge) != 43) return 0;

    sha256(verifier, vlen, digest);
    b64url_encode(digest, 32, computed);   /* exactly 43 chars, unpadded */
    return sha256_ct_equal(computed, challenge, 43);
}
