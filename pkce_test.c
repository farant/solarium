/* pkce_test.c — PKCE S256 verify against the RFC 7636 Appendix B vector,
   plus negatives. Built by `build.sh pkcetest` with ASan/UBSan. */
#include "pkce.h"
#include <stdio.h>

static int g_fail = 0;
static void expect(int cond, const char *what) {
    if (!cond) { printf("FAIL: %s\n", what); g_fail = 1; }
    else printf("ok   %s\n", what);
}

int main(void) {
    /* RFC 7636 Appendix B */
    const char *verifier  = "dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk";
    const char *challenge = "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM";

    expect(pkce_s256_verify(verifier, challenge) == 1, "RFC 7636 vector verifies");
    expect(pkce_s256_verify("Zm9vYmFyZm9vYmFyZm9vYmFyZm9vYmFyZm9vYmFyWFla", challenge) == 0,
           "wrong verifier fails");
    expect(pkce_s256_verify(verifier, verifier) == 0,
           "plain-style (challenge == verifier) is not S256");
    expect(pkce_s256_verify("short", challenge) == 0, "too-short verifier rejected");
    expect(pkce_s256_verify(verifier, "tooshort") == 0, "malformed challenge rejected");
    expect(pkce_s256_verify(0, challenge) == 0, "NULL verifier safe");
    expect(pkce_s256_verify(verifier, 0) == 0, "NULL challenge safe");

    if (g_fail) { printf("pkce_test: FAIL\n"); return 1; }
    printf("pkce_test: all ok\n");
    return 0;
}
