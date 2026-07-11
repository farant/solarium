#!/bin/sh
# srv_test.sh — integration gauntlet for solsrv: builds, seeds a scratch db,
# boots the server, and drives the real HTTP surface with curl. Full-strength
# PBKDF2 makes each login ~0.5s; the whole run is ~10s by design.
set -eu

PORT=18080
BASE="http://127.0.0.1:$PORT"
DB=srv_itest.db
JAR=srv_itest.cookies
PW=hunter2boogaloo

rm -f "$DB" "$DB-wal" "$DB-shm" "$JAR"
./build.sh server >/dev/null

fail() { echo "FAIL: $1"; exit 1; }

printf '%s' "$PW" | ./solsrv -d "$DB" --adduser fran
SEED_OUT=$(./solsrv -d "$DB" --seed)
BID=$(echo "$SEED_OUT" | sed -n 's/^card board \([A-Za-z0-9]*\)$/\1/p')
[ ${#BID} = 26 ] || fail "seed did not report a card-board nid, got '$BID'"

./solsrv -p 127.0.0.1:$PORT -d "$DB" &
SRV=$!
trap 'kill $SRV 2>/dev/null || true; rm -f "$JAR" dup_err.txt' EXIT
sleep 1

[ "$(curl -fsS $BASE/health)" = "ok" ] || fail "health"
echo "PASS health"

# a second solsrv on the same port must REFUSE (not silently co-bind, which
# macOS SO_REUSEADDR would otherwise allow) — see srv_net.c
if ./solsrv -p 127.0.0.1:$PORT -d "$DB" 2>dup_err.txt; then
    fail "second solsrv on the in-use port should have refused to start"
fi
grep -q 'already in use' dup_err.txt || fail "port-in-use refusal message missing"
rm -f dup_err.txt
echo "PASS port-in-use refusal"

code=$(curl -s -o /dev/null -w '%{http_code}' $BASE/boards)
[ "$code" = "302" ] || fail "unauth /boards should 302, got $code"
echo "PASS unauth redirect"

curl -fsS $BASE/login | grep -q '<form method="post" action="/login">' || fail "login page form"
echo "PASS login page"

code=$(curl -s -o /dev/null -w '%{http_code}' $BASE/nowhere)
[ "$code" = "404" ] || fail "unknown path should 404, got $code"
echo "PASS 404"

code=$(curl -s -o /dev/null -w '%{http_code}' -d "user=fran&pass=wrongwrong" $BASE/login)
[ "$code" = "403" ] || fail "bad login should 403, got $code"
echo "PASS bad login"

code=$(curl -s -o /dev/null -w '%{http_code}' -c "$JAR" -d "user=fran&pass=$PW" $BASE/login)
[ "$code" = "302" ] || fail "good login should 302, got $code"
curl -fsS -b "$JAR" $BASE/boards | grep -q 'Welcome to Solarium' || fail "boards shows seeded board"
curl -fsS -b "$JAR" $BASE/boards | grep -q 'Reading list' || fail "boards shows second board"
echo "PASS login + seeded boards"

# --- oauth: discovery ---
meta=$(curl -fsS $BASE/.well-known/oauth-authorization-server)
echo "$meta" | grep -q '"issuer"' || fail "AS metadata has issuer"
echo "$meta" | grep -q '"authorization_endpoint"' || fail "AS metadata authorization_endpoint"
echo "$meta" | grep -q '"token_endpoint"' || fail "AS metadata token_endpoint"
echo "$meta" | grep -q '"registration_endpoint"' || fail "AS metadata registration_endpoint"
echo "$meta" | grep -q 'S256' || fail "AS metadata advertises S256"
echo "$meta" | grep -q 'boards:read' || fail "AS metadata advertises scopes"
res=$(curl -fsS $BASE/.well-known/oauth-protected-resource)
echo "$res" | grep -q '"resource"' || fail "PR metadata has resource"
echo "$res" | grep -q '/mcp' || fail "PR metadata resource points at /mcp"
echo "PASS oauth discovery"

# --- oauth: dynamic client registration ---
reg='{"redirect_uris":["https://claude.ai/api/mcp/auth_callback"],"client_name":"itest client"}'
CID=$(curl -fsS -X POST -d "$reg" $BASE/oauth/register | sed -n 's/.*"client_id":"\([^"]*\)".*/\1/p')
[ ${#CID} = 43 ] || fail "register returns a 43-char client_id, got '$CID'"
code=$(curl -s -o /dev/null -w '%{http_code}' -X POST -d '{"client_name":"no uris"}' $BASE/oauth/register)
[ "$code" = "400" ] || fail "register without redirect_uris should 400, got $code"
echo "PASS oauth register"

# --- oauth: authorize (consent) ---
AUTHQ="response_type=code&client_id=$CID&redirect_uri=https%3A%2F%2Fclaude.ai%2Fapi%2Fmcp%2Fauth_callback&scope=boards%3Aread%20boards%3Awrite&state=xyz&code_challenge=E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM&code_challenge_method=S256"
code=$(curl -s -o /dev/null -w '%{http_code}' "$BASE/oauth/authorize?$AUTHQ")
[ "$code" = "302" ] || fail "unauth authorize should 302 to login, got $code"
page=$(curl -fsS -b "$JAR" "$BASE/oauth/authorize?$AUTHQ")
echo "$page" | grep -q 'itest client' || fail "consent page shows client name"
echo "$page" | grep -q 'Read your boards' || fail "consent page shows scope description"
echo "$page" | grep -q 'name="csrf"' || fail "consent page has a csrf field"
code=$(curl -s -o /dev/null -w '%{http_code}' -b "$JAR" "$BASE/oauth/authorize?response_type=code&client_id=$CID&redirect_uri=https%3A%2F%2Fevil.example%2Fcb&scope=boards%3Aread&code_challenge=E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM&code_challenge_method=S256")
[ "$code" = "400" ] || fail "bad redirect_uri should 400 (no open redirect), got $code"
echo "PASS oauth authorize (consent)"

# --- oauth: authorize POST (issue code) ---
# grab the csrf token from the consent page
CSRF=$(curl -fsS -b "$JAR" "$BASE/oauth/authorize?$AUTHQ" | sed -n 's/.*name="csrf" value="\([^"]*\)".*/\1/p')
[ ${#CSRF} = 43 ] || fail "extracted csrf token, got '$CSRF'"
# Allow -> 302 with ?code=
LOC=$(curl -s -o /dev/null -D - -b "$JAR" \
    --data-urlencode "client_id=$CID" \
    --data-urlencode "redirect_uri=https://claude.ai/api/mcp/auth_callback" \
    --data-urlencode "scope=boards:read boards:write" \
    --data-urlencode "state=xyz" \
    --data-urlencode "code_challenge=E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM" \
    --data-urlencode "resource=$BASE/mcp" \
    --data-urlencode "csrf=$CSRF" \
    --data-urlencode "decision=allow" \
    $BASE/oauth/authorize | tr -d '\r')
echo "$LOC" | grep -q 'Location: https://claude.ai/api/mcp/auth_callback?code=' || fail "allow issues a code redirect"
echo "$LOC" | grep -q 'state=xyz' || fail "code redirect echoes state"
CODE=$(echo "$LOC" | sed -n 's#.*[?&]code=\([^&]*\).*#\1#p')
[ ${#CODE} = 43 ] || fail "extracted auth code, got '$CODE'"
# a wrong csrf is rejected
code=$(curl -s -o /dev/null -w '%{http_code}' -b "$JAR" \
    --data-urlencode "client_id=$CID" \
    --data-urlencode "redirect_uri=https://claude.ai/api/mcp/auth_callback" \
    --data-urlencode "scope=boards:read" \
    --data-urlencode "code_challenge=E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM" \
    --data-urlencode "csrf=wrongwrongwrongwrongwrongwrongwrongwrongwro" \
    --data-urlencode "decision=allow" \
    $BASE/oauth/authorize)
[ "$code" = "403" ] || fail "wrong csrf should 403, got $code"
echo "PASS oauth authorize (code)"

# --- oauth: token exchange + rotation ---
VERIFIER="dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk"
TOK=$(curl -fsS -X POST \
    --data-urlencode "grant_type=authorization_code" \
    --data-urlencode "code=$CODE" \
    --data-urlencode "redirect_uri=https://claude.ai/api/mcp/auth_callback" \
    --data-urlencode "client_id=$CID" \
    --data-urlencode "code_verifier=$VERIFIER" \
    $BASE/oauth/token)
echo "$TOK" | grep -q '"token_type":"Bearer"' || fail "token response is Bearer"
echo "$TOK" | grep -q '"boards:read boards:write"' || fail "token echoes granted scope"
AT=$(echo "$TOK" | sed -n 's/.*"access_token":"\([^"]*\)".*/\1/p')
RT=$(echo "$TOK" | sed -n 's/.*"refresh_token":"\([^"]*\)".*/\1/p')
[ ${#AT} = 43 ] && [ ${#RT} = 43 ] || fail "access+refresh tokens present"
# reusing a spent code fails
code=$(curl -s -o /dev/null -w '%{http_code}' -X POST \
    --data-urlencode "grant_type=authorization_code" --data-urlencode "code=$CODE" \
    --data-urlencode "redirect_uri=https://claude.ai/api/mcp/auth_callback" \
    --data-urlencode "client_id=$CID" --data-urlencode "code_verifier=$VERIFIER" \
    $BASE/oauth/token)
[ "$code" = "400" ] || fail "spent code should 400, got $code"
# refresh rotation: new tokens, old refresh dies
TOK2=$(curl -fsS -X POST --data-urlencode "grant_type=refresh_token" \
    --data-urlencode "refresh_token=$RT" --data-urlencode "client_id=$CID" $BASE/oauth/token)
RT2=$(echo "$TOK2" | sed -n 's/.*"refresh_token":"\([^"]*\)".*/\1/p')
[ ${#RT2} = 43 ] && [ "$RT2" != "$RT" ] || fail "refresh rotated to a new token"
code=$(curl -s -o /dev/null -w '%{http_code}' -X POST --data-urlencode "grant_type=refresh_token" \
    --data-urlencode "refresh_token=$RT" --data-urlencode "client_id=$CID" $BASE/oauth/token)
[ "$code" = "400" ] || fail "old refresh token should be dead after rotation, got $code"
echo "PASS oauth token exchange + rotation"

# a fresh code with a WRONG verifier fails PKCE
CSRF=$(curl -fsS -b "$JAR" "$BASE/oauth/authorize?$AUTHQ" | sed -n 's/.*name="csrf" value="\([^"]*\)".*/\1/p')
LOC=$(curl -s -o /dev/null -D - -b "$JAR" \
    --data-urlencode "client_id=$CID" --data-urlencode "redirect_uri=https://claude.ai/api/mcp/auth_callback" \
    --data-urlencode "scope=boards:read" --data-urlencode "code_challenge=E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM" \
    --data-urlencode "resource=$BASE/mcp" --data-urlencode "csrf=$CSRF" --data-urlencode "decision=allow" \
    $BASE/oauth/authorize | tr -d '\r')
CODE2=$(echo "$LOC" | sed -n 's#.*[?&]code=\([^&]*\).*#\1#p')
code=$(curl -s -o /dev/null -w '%{http_code}' -X POST --data-urlencode "grant_type=authorization_code" \
    --data-urlencode "code=$CODE2" --data-urlencode "redirect_uri=https://claude.ai/api/mcp/auth_callback" \
    --data-urlencode "client_id=$CID" --data-urlencode "code_verifier=wrongVERIFIERwrongVERIFIERwrongVERIFIERwro" \
    $BASE/oauth/token)
[ "$code" = "400" ] || fail "wrong PKCE verifier should 400, got $code"
echo "PASS oauth PKCE enforcement"

# --- web: board detail page ---
curl -fsS -b "$JAR" $BASE/boards/$BID | grep -q 'Welcome to Solarium' \
    || fail "detail page shows the board title"
curl -fsS -b "$JAR" $BASE/boards/$BID | grep -q 'first card text' \
    || fail "detail page shows a seeded card"
echo "PASS board detail"

code=$(curl -s -o /dev/null -w '%{http_code}' -b "$JAR" $BASE/boards/01BOGUSNIDAAAAAAAAAAAAAAAA)
[ "$code" = "404" ] || fail "unknown board should 404, got $code"
echo "PASS detail 404"

code=$(curl -s -o /dev/null -w '%{http_code}' $BASE/boards/$BID)
[ "$code" = "302" ] || fail "unauth detail should 302, got $code"
echo "PASS detail unauth redirect"

./solsrv -d "$DB" --seed 2>/dev/null && fail "re-seed should refuse" || true
echo "PASS seed refuses twice"

code=$(curl -s -o /dev/null -w '%{http_code}' -b "$JAR" -X POST $BASE/logout)
[ "$code" = "302" ] || fail "logout should 302, got $code"
code=$(curl -s -o /dev/null -w '%{http_code}' -b "$JAR" $BASE/boards)
[ "$code" = "302" ] || fail "session dead after logout, got $code"
echo "PASS logout"

# --- sync: device auth + worlds ---
DTOK=$(curl -fsS -X POST -d '{"user":"fran","pass":"'$PW'","machine":"01MACHAAAAAAAAAAAAAAAAAAAA","name":"itest"}' $BASE/auth/device | sed -n 's/.*"token":"\([^"]*\)".*/\1/p')
[ ${#DTOK} = 43 ] || fail "device token, got '$DTOK'"
echo "PASS device auth"

code=$(curl -s -o /dev/null -w '%{http_code}' -X POST -d '{"user":"fran","pass":"wrongwrong","machine":"01MACHAAAAAAAAAAAAAAAAAAAA","name":"x"}' $BASE/auth/device)
[ "$code" = "403" ] || fail "device auth bad pass should 403, got $code"
echo "PASS device auth bad pass"

code=$(curl -s -o /dev/null -w '%{http_code}' -X POST -H "Authorization: Bearer $DTOK" -d '{"world_id":"01WORLDITESTAAAAAAAAAAAAAA","name":"itest world"}' $BASE/worlds)
[ "$code" = "200" ] || fail "worlds register should 200, got $code"
code=$(curl -s -o /dev/null -w '%{http_code}' -X POST -H "Authorization: Bearer $DTOK" -d '{"world_id":"01WORLDITESTAAAAAAAAAAAAAA","name":"renamed"}' $BASE/worlds)
[ "$code" = "200" ] || fail "worlds re-register idempotent, got $code"
code=$(curl -s -o /dev/null -w '%{http_code}' -X POST -d '{"world_id":"01WORLDITESTAAAAAAAAAAAAAA","name":"x"}' $BASE/worlds)
[ "$code" = "401" ] || fail "worlds without token should 401, got $code"
echo "PASS worlds"

# --- sync: two-device push/pull ---
DTOK2=$(curl -fsS -X POST -d '{"user":"fran","pass":"'$PW'","machine":"01MACHBBBBBBBBBBBBBBBBBBBB","name":"itest2"}' $BASE/auth/device | sed -n 's/.*"token":"\([^"]*\)".*/\1/p')
[ ${#DTOK2} = 43 ] || fail "second device token"

W=01WORLDITESTAAAAAAAAAAAAAA
push='{"world_id":"'$W'","ops":[
 {"client_op":"01OPPUSHAAAAAAAAAAAAAAAAAA","entity_kind":"board","entity_nid":"01BRDPUSHAAAAAAAAAAAAAAAAA","op":"create","payload":{"title":"From device A"}},
 {"client_op":"01OPPUSHBBBBBBBBBBBBBBBBBB","entity_kind":"card","entity_nid":"01CRDPUSHAAAAAAAAAAAAAAAAA","op":"create","payload":{"board":"01BRDPUSHAAAAAAAAAAAAAAAAA","page":"/","kind":"note","text":"hello sync","x":0.1,"y":0.2,"w":0.4,"h":0.3}}]}'
CUR=$(curl -fsS -X POST -H "Authorization: Bearer $DTOK" -d "$push" $BASE/sync/push | sed -n 's/.*"cursor":\([0-9]*\).*/\1/p')
[ -n "$CUR" ] && [ "$CUR" -gt 0 ] || fail "push returns cursor, got '$CUR'"
echo "PASS push"

CUR2=$(curl -fsS -X POST -H "Authorization: Bearer $DTOK" -d "$push" $BASE/sync/push | sed -n 's/.*"cursor":\([0-9]*\).*/\1/p')
[ "$CUR2" = "$CUR" ] || fail "idempotent re-push should return same cursor ($CUR vs $CUR2)"
echo "PASS idempotent re-push"

pull=$(curl -fsS -H "Authorization: Bearer $DTOK2" "$BASE/sync/pull?world=$W&after=0")
echo "$pull" | grep -q '"entity_nid":"01BRDPUSHAAAAAAAAAAAAAAAAA"' || fail "device B pulls the board"
echo "$pull" | grep -q '"text":"hello sync"' || fail "device B pulls the card payload"
echo "$pull" | grep -q '"origin":"01MACHAAAAAAAAAAAAAAAAAAAA"' || fail "origin device carried"
echo "PASS pull"

edit='{"world_id":"'$W'","ops":[{"client_op":"01OPEDITAAAAAAAAAAAAAAAAAA","entity_kind":"card","entity_nid":"01CRDPUSHAAAAAAAAAAAAAAAAA","op":"update","payload":{"text":"edited on B"}}]}'
curl -fsS -X POST -H "Authorization: Bearer $DTOK2" -d "$edit" $BASE/sync/push >/dev/null
pull=$(curl -fsS -H "Authorization: Bearer $DTOK" "$BASE/sync/pull?world=$W&after=$CUR")
echo "$pull" | grep -q '"text":"edited on B"' || fail "device A pulls B's edit after cursor"
echo "$pull" | grep -qv '"entity_nid":"01BRDPUSHAAAAAAAAAAAAAAAAA"' || true
echo "PASS cross-device edit"

code=$(curl -s -o /dev/null -w '%{http_code}' -X POST -H "Authorization: Bearer $DTOK" -d '{"world_id":"01WORLDNOSUCHAAAAAAAAAAAAA","ops":[]}' $BASE/sync/push)
[ "$code" = "400" ] || fail "push to unknown world should 400, got $code"
echo "PASS unknown world rejected"

i=0
while [ $i -lt 10 ]; do
    curl -s -o /dev/null -d "user=fran&pass=wrongwrong" $BASE/login
    i=$((i+1))
done
code=$(curl -s -o /dev/null -w '%{http_code}' -d "user=fran&pass=$PW" $BASE/login)
[ "$code" = "429" ] || fail "throttle should 429 after 10 fails, got $code"
echo "PASS throttle"

code=$(curl -s -o /dev/null -w '%{http_code}' -H 'X-Forwarded-For: 10.9.9.9' -d "user=fran&pass=wrongwrong" $BASE/login)
[ "$code" = "403" ] || fail "XFF re-keys throttle: expected 403 fresh bucket, got $code"
echo "PASS throttle XFF keying"

echo "ALL PASS"
