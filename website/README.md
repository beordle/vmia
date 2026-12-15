# website: the wisp.me homepage

The project's homepage at https://wisp.me/ (English) and https://wisp.me/zh/ (Chinese): what vmia
is, the launch story (save a running process in the browser, share a link, resume it natively),
how it is built, where a snapshot has been resumed, the install commands, performance numbers,
what other ways of running Linux programs ask of you, and what vmia is not. The terminal page itself is
play.wisp.me (`runtime/embed/web/`), the download index wisp.me/downloads
(`runtime/embed/web/cloudflare/downloads/`). This directory holds no runtime code: nothing here is
in `runtime/sources.txt`, and `runtime/tools/check_layout.sh` does not look here.

| Path | What |
| --- | --- |
| `src/index.html`, `src/zh/index.html` | the two pages, plain HTML; `@@NAME@@` are fields `build.py` fills |
| `src/site/` | the style sheet, the one small script (Copy buttons, the card's counter), the logo |
| `build.py` | `python3 website/build.py OUT [--version TAG] [--summary FILE]`: copies `src/` to OUT and fills the version badge (TAG, the newest published release; none: "alpha") and the performance numbers (FILE, the nightly matrix's `summary.json`) |
| `perf.json` | a copy of the perf-data branch's `summary.json`, so that a build needs no network |
| `five-ways.json` | the stand-in for the five-way comparison (same source: native, vmia, vmia's wasm32 path, WASI in Wasmtime, x86-64 in a browser): every ratio null, shown as "measuring", until `summary.json` carries a `five_ways` object of the same shape |
| `../tests/migrate/MATRIX.json` | not here: the migration table and graph's source, owned by the tests (check A holds each cell to the test it names) |
| `worker.mjs`, `wrangler.jsonc` | the Cloudflare Worker `vmia-home` that serves the build (static assets) on the apex's routes, with a strict content security policy |

Rules the pages keep: no framework, no external font, script, style or image, no tracker or
cookie; system fonts; mobile first (it must read at 390 px); `prefers-reduced-motion` honoured;
every claim backed by `README.md`, `AGENTS.md` or the design notes (state what is early or not
verified); a claim about another project links that project's own documentation, from the
comparison's notes only. Diagrams are inline SVG styled from `home.css` (no style attributes: the
content security policy refuses them): the architecture is hand-written in each page, the migration
graph and the performance bars are drawn by `build.py` from the data. The two languages carry the same links and sections. The positioning is in one place
per language, the block marked `HERO` in each page; the numbers are `build.py`'s fields
(`perf_fields`), the words around them the block marked `STATS`.

## Look at it locally

```sh
python3 website/build.py /tmp/home
node tests/website/home.mjs "$(npm root -g)/playwright" /tmp/home /tmp/home-shots   # checks, and screenshots
```

Any static server shows `/tmp/home` too (`python3 -m http.server -d /tmp/home`), without the
Worker's headers.

## Checks

- A: `tests/website/test_home.py` builds both pages and checks fields, structure, links, the
  install commands against `README.md`, and that the homepage's routes do not overlap the mirror's.
- A: `tests/migrate/test_migration_matrix.py`: every cell of `MATRIX.json` that is not "not done"
  names files that exist and still hold the lines it quotes, in the workflow job it names.
- H: `tests/website/home.mjs` (run first by `tests/web/run.sh`) loads both languages in Chromium at
  390 and 1280 px through `worker.mjs`: no console error, nothing loaded off the page's origin, no
  sideways scrolling (the tables scroll in their own boxes, first column held), the three diagrams
  fit with text of 9 px or more, Copy works, the counter stands still under reduced motion.

## Deploy

`.github/workflows/website.yml`, on GitHub's hosted runner: on every push to main that changes
`website/`, on each published release (called by `release.yml`), and by a dispatch on main. It
builds main's `website/` with the newest release's tag and the current `summary.json`, runs
`wrangler deploy` here, and reads `/` and `/zh/` back from https://wisp.me/. What must exist on
Cloudflare first, and what happens to what the apex served before, is in
`runtime/refactor/51-release.md`, section 4.3.
