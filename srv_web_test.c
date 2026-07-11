/* srv_web_test.c — the pure HTML layer: builder growth, escape correctness,
   page shape (form action, escaped titles, empty state). No server, no DB.
   Built by `build.sh srvwebtest` with ASan/UBSan. */

#include "srv_web.h"

#include <stdio.h>
#include <string.h>

static int g_fail = 0;
static void expect(int cond, const char *what) {
    if (!cond) { printf("FAIL: %s\n", what); g_fail = 1; }
    else printf("ok   %s\n", what);
}

int main(void) {
    Sb s;
    WebBoardRow rows[2];
    int i;

    /* builder grows past its initial capacity */
    sb_init(&s);
    for (i = 0; i < 1000; i++) sb_puts(&s, "0123456789");
    expect(s.len == 10000 && strlen(s.buf) == 10000, "sb grows to 10k");
    sb_free(&s);

    /* escape: every special, embedded in text */
    sb_init(&s);
    sb_put_html(&s, "a<b>&\"c'd");
    expect(strcmp(s.buf, "a&lt;b&gt;&amp;&quot;c&#39;d") == 0, "html escape");
    sb_free(&s);

    sb_init(&s);
    sb_put_long(&s, -12345L);
    expect(strcmp(s.buf, "-12345") == 0, "sb_put_long");
    sb_free(&s);

    /* login page */
    sb_init(&s);
    web_page_login(&s, NULL, "/oauth/authorize?x=1");
    expect(strstr(s.buf, "<form method=\"post\" action=\"/login\">") != NULL,
           "login form present");
    expect(strstr(s.buf, "class=\"err\"") == NULL, "no error block by default");
    expect(strstr(s.buf, "name=\"next\"") != NULL, "login form carries next field");
    expect(strstr(s.buf, "/oauth/authorize?x=1") != NULL, "next value present");
    sb_free(&s);

    sb_init(&s);
    web_page_login(&s, "Bad username or password.", NULL);
    expect(strstr(s.buf, "Bad username or password.") != NULL, "error text shown");
    sb_free(&s);

    /* boards page: titles escaped, linked, with world + attribution */
    memset(rows, 0, sizeof rows);
    strcpy(rows[0].nid, "AAAAAAAAAAAAAAAAAAAAAAAAAA");
    strcpy(rows[0].title, "<script>alert(1)</script>");
    strcpy(rows[0].world, "Home");
    strcpy(rows[0].by, "fran");
    rows[0].updated_at = 100;
    strcpy(rows[1].nid, "BBBBBBBBBBBBBBBBBBBBBBBBBB");
    strcpy(rows[1].title, "Reading & writing");
    /* rows[1].world and rows[1].by left empty on purpose */
    rows[1].updated_at = 200;

    sb_init(&s);
    web_page_boards(&s, rows, 2, 300L);
    expect(strstr(s.buf, "<script>alert(1)</script>") == NULL, "script tag not raw");
    expect(strstr(s.buf, "&lt;script&gt;") != NULL, "script tag escaped");
    expect(strstr(s.buf, "Reading &amp; writing") != NULL, "ampersand escaped");
    expect(strstr(s.buf, "action=\"/logout\"") != NULL, "logout form present");
    expect(strstr(s.buf, "href=\"/boards/AAAAAAAAAAAAAAAAAAAAAAAAAA\"") != NULL,
           "board title links to detail");
    expect(strstr(s.buf, "Home") != NULL, "world label shown");
    expect(strstr(s.buf, "by fran") != NULL, "attribution username shown");
    expect(strstr(s.buf, "by system") != NULL, "empty actor renders as system");
    sb_free(&s);

    /* empty state */
    sb_init(&s);
    web_page_boards(&s, rows, 0, 300L);
    expect(strstr(s.buf, "No boards yet") != NULL, "empty state");
    sb_free(&s);

    /* error page */
    sb_init(&s);
    web_page_error(&s, 404, "No such page.");
    expect(strstr(s.buf, "404") != NULL && strstr(s.buf, "No such page.") != NULL,
           "error page");
    sb_free(&s);

    /* web_reltime: deterministic buckets (now passed in, not read from clock) */
    {
        char rt[32];
        web_reltime(1000L, 1000L, rt);
        expect(strcmp(rt, "just now") == 0, "reltime just now");
        web_reltime(1000L, 940L, rt);           /* delta 60 */
        expect(strcmp(rt, "1 min ago") == 0, "reltime minutes");
        web_reltime(10000L, 2800L, rt);         /* delta 7200 */
        expect(strcmp(rt, "2 h ago") == 0, "reltime hours");
        web_reltime(200000L, 27200L, rt);       /* delta 172800 */
        expect(strcmp(rt, "2 days ago") == 0, "reltime days");
        web_reltime(5000000L, 0L, rt);          /* delta > 30 days; then=epoch */
        expect(strcmp(rt, "on 1970-01-01") == 0, "reltime absolute date");
    }

    /* board detail: header, page grouping, badges, alias/picture, escaping */
    {
        WebBoardRow board;
        WebCardRow cards[4];
        Sb d;
        memset(&board, 0, sizeof board);
        strcpy(board.title, "Welcome to Solarium");
        strcpy(board.world, "Home");
        strcpy(board.by, "fran");
        board.updated_at = 100;

        memset(cards, 0, sizeof cards);
        strcpy(cards[0].page, "/");    strcpy(cards[0].kind, "note");
        cards[0].text = "hello world";
        strcpy(cards[1].page, "/");    strcpy(cards[1].kind, "alias");
        cards[1].text = "Reading list";
        strcpy(cards[2].page, "/ideas"); strcpy(cards[2].kind, "picture");
        cards[2].text = "cabin.png";
        strcpy(cards[3].page, "/ideas"); strcpy(cards[3].kind, "note");
        cards[3].text = "<script>bad</script>";

        sb_init(&d);
        web_page_board(&d, &board, cards, 4, 0, 300L);
        expect(strstr(d.buf, "href=\"/boards\"") != NULL, "detail back-link");
        expect(strstr(d.buf, "Welcome to Solarium") != NULL, "detail board title");
        expect(strstr(d.buf, "by fran") != NULL, "detail board attribution");
        expect(strstr(d.buf, "<h2>Page /</h2>") != NULL, "page heading /");
        expect(strstr(d.buf, "<h2>Page /ideas</h2>") != NULL, "page heading /ideas");
        expect(strstr(d.buf, "[note]") != NULL, "note badge");
        expect(strstr(d.buf, "[alias]") != NULL, "alias badge");
        expect(strstr(d.buf, "[pic]") != NULL, "picture badge");
        expect(strstr(d.buf, "→ Reading list") != NULL, "alias arrow");
        expect(strstr(d.buf, "(image not synced)") != NULL, "picture placeholder");
        expect(strstr(d.buf, "<script>bad") == NULL, "card text not raw");
        expect(strstr(d.buf, "&lt;script&gt;bad") != NULL, "card text escaped");
        sb_free(&d);

        /* empty board */
        sb_init(&d);
        web_page_board(&d, &board, cards, 0, 0, 300L);
        expect(strstr(d.buf, "No cards on this board yet") != NULL, "empty board");
        sb_free(&d);

        /* truncation notice */
        sb_init(&d);
        web_page_board(&d, &board, cards, 4, 1, 300L);
        expect(strstr(d.buf, "showing first 2000 cards") != NULL, "cap notice");
        sb_free(&d);
    }

    if (g_fail) { printf("srv_web_test: FAIL\n"); return 1; }
    printf("srv_web_test: all ok\n");
    return 0;
}
