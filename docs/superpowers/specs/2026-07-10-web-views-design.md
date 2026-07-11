# Web Views — Design

**Date:** 2026-07-10
**Status:** Approved direction; ready for an implementation plan.
**Sub-project:** 3 of the server arc (foundation ✅ · sync ✅ · **web views** · MCP+OAuth).
**Umbrella spec:** `docs/superpowers/specs/2026-07-01-server-sync-web-mcp-architecture-design.md`
(§3 decomposition, §7 surfaces).

---

## 1. Goal

Read-only, server-rendered web views over the data that sync already lands in
the server's projection tables: a flat list of boards and a per-board page that
shows the board's cards grouped by page. No JavaScript, no framework, no new
dependencies, no schema or projection change. Extend the existing `srv_web.c` /
`srv_main.c` seam rather than introducing new machinery.

**Done =** a signed-in user can browse `GET /boards`, click into
`GET /boards/<nid>`, and read the board's cards (with inline attribution),
served as hand-rolled escaped HTML; unit tests and the integration gauntlet
cover the new surface.

## 2. Settled decisions (from brainstorming)

| Decision | Choice | Consequence |
|---|---|---|
| **Read visibility** | **Fully shared** — any signed-in user sees all worlds/boards | No new tables. Matches the umbrella spec's "shared data, not multi-tenant." The sync-API authorization gap (any device can push/pull any world) stays a **sub-project-4 (OAuth)** concern, not addressed here. |
| **Navigation** | **Flat `/boards` list**, world name shown as a muted label | Matches umbrella §7 exactly (`/boards` + `/boards/<nid>`). Boards with an empty `world_id` (seeded/legacy) simply show no world label. No world-index pages. |
| **Detail fidelity** | **Cards listed, grouped by page**, in spatial reading order | No board-dimension projection needed; no missing-image placeholders. Not a spatial CSS recreation. |
| **Attribution** | **Minimal inline** — "updated *when* by *who*" | A `users` join on the existing `updated_by` / `updated_at` columns. No events-log querying, no activity/history page. `actor_id`/`updated_by` of 0 renders as "system". |

None of these require a migration or a change to the event projections in
`srv_events.c`.

## 3. Architecture & routing

Two new **read-only** routes join the existing table in `srv_main.c`:

| Method | Path | Handler | Purpose |
|---|---|---|---|
| GET | `/boards` | `h_boards_get` *(enrich existing)* | flat board list + world label + attribution |
| GET | `/boards/<nid>` | `h_board_get` *(new)* | one board: cards grouped by page |

**Routing.** CivetWeb's single catch-all (`"**"`) already dispatches through
`ROUTES[]` by exact `local_uri` match. `/boards/<nid>` is a path parameter, so
`route_all` gains a fallback after the exact-match loop: if nothing matched and
`request_method` is `GET` and `local_uri` begins with `/boards/`
(`strncmp(local_uri, "/boards/", 8) == 0`), dispatch to `h_board_get`, which
reads the trailing segment as the board nid. Exact matches (`/boards`, and any
other route) still win first because the loop runs before the fallback.

**Auth.** Identical to the existing `h_boards_get`: `req_user(c, app, NULL) == 0`
→ 302 redirect to `/login`. Applied in both handlers before any query.

**Data access.** The existing read path: `srv_db_ropen(&app->db)` for a
read-only connection, prepared statements, `srv_db_rclose` when done. No writes,
so no `wlock`.

**No new POST forms**, therefore **no CSRF work this sub-project**. The existing
logout POST is unchanged. The umbrella spec's "CSRF token on any future POST
form" remains future work for whenever a mutating web form is added.

## 4. Data queries & rendering

The seam is preserved: `srv_main.c` handlers run SQL and fill row structs;
pure whole-page renderers in `srv_web.c` turn rows into escaped HTML; the
`srv_web` unit test feeds rows to the renderers directly. Every dynamic value
goes through `sb_put_html`.

### 4.1 `/boards` — enriched list

One query; `LEFT JOIN`s so an empty world or a system actor degrade to blank:

```sql
SELECT b.nid, b.title, b.updated_at,
       COALESCE(w.name,''), COALESCE(u.name,'')
FROM boards b
LEFT JOIN worlds w ON w.world_id = b.world_id AND b.world_id <> ''
LEFT JOIN users  u ON u.id = b.updated_by AND b.updated_by <> 0
WHERE b.deleted = 0
ORDER BY b.updated_at DESC, b.nid
LIMIT 256
```

`WebBoardRow` gains `world[64]` and `by[64]` (an empty `by` renders as "system").
Each row renders as a linked title (`<a href="/boards/<nid>">`) followed by a
muted line: `<world> · updated <reltime> by <user|system>` (the world segment
and its separator are omitted when there is no world). The previous bare-nid
`<span>` is removed.

### 4.2 `/boards/<nid>` — detail

Two queries.

**Header** — the board's own title, world, and attribution:

```sql
SELECT b.title, COALESCE(w.name,''), b.updated_at, COALESCE(u.name,'')
FROM boards b
LEFT JOIN worlds w ON w.world_id = b.world_id AND b.world_id <> ''
LEFT JOIN users  u ON u.id = b.updated_by AND b.updated_by <> 0
WHERE b.nid = ?1 AND b.deleted = 0
```

No row (unknown or deleted nid) → `web_page_error(out, 404, "No such board.")`,
sent with HTTP status 404.

**Cards** — grouped by page, spatial reading order:

```sql
SELECT c.nid, c.page, c.kind, c.text, c.updated_at, COALESCE(u.name,'')
FROM cards c
LEFT JOIN users u ON u.id = c.updated_by AND c.updated_by <> 0
WHERE c.board_nid = ?1 AND c.deleted = 0
ORDER BY c.page, c.y DESC, c.x ASC
LIMIT 2000
```

`ORDER BY c.page, c.y DESC, c.x ASC` yields spatial reading order within each
page: card positions are **board-local, bottom-origin** (from `sync_snap.c`:
`x = o->pos.x`, `y = o->pos.y`), so a higher `y` is higher up (emit first) and a
lower `x` is further left. The renderer walks the page-sorted array in a single
pass, emitting a `Page <name>` heading whenever `page` changes from the previous
row.

### 4.3 Row structs

```c
typedef struct WebBoardRow {
    char nid[NID_LEN + 1];
    char title[256];
    char world[64];        /* "" when the board has no world */
    char by[64];           /* "" -> rendered as "system"      */
    long updated_at;
} WebBoardRow;

typedef struct WebCardRow {
    char  nid[NID_LEN + 1];
    char  page[64];
    char  kind[32];
    char *text;            /* OWNED: malloc'd full card text, freed by the
                              handler after the page renders. No cap. */
    char  by[64];          /* "" -> "system" */
    long  updated_at;
} WebCardRow;
```

**Card text is dynamically allocated and never truncated** — a note card is
freeform writable content and is the one genuinely unbounded field; of
everything on the page it is the worst thing to clip. The handler `malloc`s a
copy of `cards.text` per row and frees it after `web_page_board` returns.
Everything else is a short label (title, world, username, page, kind) and stays
a fixed buffer; truncating a label is harmless. Usernames are already validated
to `[a-z0-9_-]{1,32}`, so 64 is ample.

Total per-request memory is bounded by actual authored content plus the
2000-row cap — realistically kilobytes, worst case low megabytes for one board.

### 4.4 Rendering rules (pure `srv_web.c` layer)

- **Kind → badge:** `[note]`, `[file]`, `[alias]`, `[pic]` (`picture`),
  `[map]`, `[book]` (`folderbook`); an unrecognized kind renders the raw
  (escaped) kind string in brackets. `alias` prefixes its text with `→`.
  `picture` appends a muted `(image not synced)` after its text.
- **Relative time:** a pure helper
  `void web_reltime(long now, long then, char out[32])` producing
  "just now" (< 60 s), "N min ago" (< 60 min), "N h ago" (< 24 h),
  "N days ago" (< 30 days), else absolute `on YYYY-MM-DD`. `now` is a
  **parameter** — the handler passes `time(NULL)`; the unit test passes a
  fixed value for deterministic assertions. Timestamps are Unix seconds.
- **Empty board:** "No cards on this board yet."
- **Cap notice:** if the 2000-card limit is reached, a muted
  "(showing first 2000 cards)" line — no silent truncation.
- **Escaping:** every dynamic value (titles, text, world, username, page,
  kind, and the nid inside `href`) passes through `sb_put_html`.
- **Navigation:** the detail page carries a `← Boards` back-link to `/boards`;
  the list keeps its existing "Sign out" control.

## 5. Testing

### 5.1 Unit — `srv_web` suite (pure; feed rows to renderers, assert on the
HTML string; runs under ASan/UBSan like the sibling suites)

- `web_reltime` at each boundary: just-now, minutes, hours, days, and the
  fall-through to absolute `YYYY-MM-DD` — deterministic via a fixed `now`.
- `web_page_board` page grouping: two pages produce two `Page` headings in the
  right order; a single page produces one.
- Kind badges: each kind maps to its badge; `alias` shows the `→` prefix;
  `picture` shows `(image not synced)`.
- Empty-board message path and the "first 2000 cards" notice path.
- **Escaping guard:** a card whose text contains `<script>`, `&`, and `"`
  emits fully escaped output (XSS regression test).
- Enriched `web_page_boards`: world label present and absent; "by system"
  (empty `by`) versus a username.

### 5.2 Integration — `srv_test.sh` (real curl against a booted server)

Extend the existing seeded-boards checks:

- The `--seed` path gains a couple of cards on the first board (via
  `srv_events_append` card events) so there is card content to assert.
- Signed-in `GET /boards/<nid>` for the seeded board returns 200 and its HTML
  contains the board title and a seeded card's text.
- `GET /boards/<bogus-nid>` returns 404.
- Unauthenticated `GET /boards/<nid>` returns 302 (redirect to `/login`).

## 6. Non-goals

Explicit, to keep scope tight:

- No editing, no POST, no CSRF (read-only views).
- No spatial CSS recreation of the whiteboard.
- No image/blob rendering — picture/map blobs are not synced.
- No per-world or per-user access control — shared-data is settled; the
  sync-API authorization gap is a sub-project-4 concern.
- No full activity/history page — attribution is inline only.
- No pagination beyond the fixed `LIMIT`s (256 boards, 2000 cards).
- No world-index pages.

## 7. Files touched

- `srv_web.h` / `srv_web.c` — enrich `WebBoardRow` + `web_page_boards`; add
  `WebCardRow`, `web_page_board`, and `web_reltime`.
- `srv_main.c` — enrich `h_boards_get` (join query, new columns); add
  `h_board_get`; add the `/boards/` prefix fallback in `route_all`; add cards
  to the `--seed` path.
- `srv_web_test.c` — new unit assertions per §5.1.
- `srv_test.sh` — new integration checks per §5.2.

No new translation units; no migration; no change to `srv_events.c` projections.
