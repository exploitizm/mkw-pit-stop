# runtime/gamebanana

Pit Stop's GameBanana browser and mod installer (`ui/menu/pit_gb.cpp` draws it): Mario Kart World's mods on GameBanana
(game 22152) listed, searched and installed into `<game>/mods`, for the PS5 and for Linux and Windows builds alike. It
is the start screen's `tools/mod/gamebanana.py` and `tools/mod/import.py` done again in C, because no Python runs in the
game (PS5). Everything here runs on one worker thread below normal priority, started when the page first asks for
something and stopped after two idle minutes with the HTTP pools freed: a game whose player never opens the page
has no thread, socket or buffer of it, and nothing runs on the game's, the replay's or the present path's threads.

Only GameBanana's public apiv11 and its own hosts (`gamebanana.com` and hosts under it: `files.`, `images.`, the
`filecacheNN.` a download is redirected to) are ever contacted; nothing of Nintendo's. A file is installed only when
GameBanana's virus scan calls it clean, its MD5 matches, it is a zip and its mod root holds RomFS files: `.rar` and
`.7z` are labelled unsupported, code patches (exefs/, `.ips`, `.pchtxt`, `.nso`, `.nro`, subsdk) and plugin-only mods
are flagged as not loadable here, and a mod with both installs its RomFS part with a warning.

| File | What it is |
|---|---|
| `gb_json.c`, `gb_json.h` | A strict JSON reader (flat node table, depth and node limits, strings unescaped on read), written for these answers |
| `gb_api.c`, `gb_api.h` | apiv11's URLs (`Mod/Index`, `Util/Search/Results`, `Mod/<id>/ProfilePage`) and answers parsed into fixed structs; the fields read are listed in the header; HTML descriptions to plain text; the host allow-list |
| `gb_hash.c`, `gb_hash.h` | MD5 (a download against GameBanana's checksum) and CRC-32 (each zip entry) |
| `gb_zip.c`, `gb_zip.h` | A zip read and checked whole before anything is written (`..`, `.`, `:`, absolute and backslash names, links, encrypted entries, zip64, more than 50,000 files or 4 GiB unpacked refused), the mod's layout found (`romfs/` at any depth, `atmosphere/contents/<title id>/`, bare RomFS folders; several roots are variants) and the chosen root's RomFS files unpacked, CRC checked; inflate is stb_image's zlib decoder (`third_party/stb`) compiled static here, each deflated entry at most 512 MiB in memory |
| `gb_install.c`, `gb_install.h` | The unpack into `mods/.gb-staging`, the `romfs/manifest.tsv` the overlay loader checks (`sdk/fs/romfs.c`: sizes, SHA-256 and the game's own file's SHA-256 from `romfs_original_sha`), `mod.json` as `import.py` writes it and `gb_meta.json`, then the rename into `mods/gb_<id>_<name>` (a reinstall swaps the old folder aside first); the installed mods listed; a mod's folder deleted (links never followed); the start screen's stale `mods/.merged` manifest removed when Pit Stop changes `MKW_MODS` |
| `gb_modlist.c`, `gb_modlist.h` | The `MKW_MODS` list as text: on (appended, loads last), off, earlier, later, at most 64 names; only the named entry moves, so mods enabled by hand or by the start screen keep their places |
| `gb_http.c`, `gb_http.h` | GETs over the platform's back end: the URL check, size limits, the body into memory or into `<file>.part` renamed once complete and its MD5 matches |
| `ps5_gb_http.c` | PS5: the console's libSceHttp over libSceSsl and libSceNet, linked like the title's other system libraries (never loaded or unloaded by hand: the first console run's unload corrupted the menu), its pools made on the first request and freed with the worker; TLS verified against the console's root certificates; redirects checked in libSceHttp's redirect callback |
| `gb_http_curl.c` | Linux and macOS: the system's libcurl through `dlopen` (no build dependency), https only, redirects checked against the allow-list |
| `gb_http_win.c` | Windows: WinHTTP through `LoadLibrary`, the final URL checked before the body is read |
| `gb_worker.c`, `gb_worker.h` | The worker thread: one listing, one mod page and one install or delete at a time, answers cached 10 minutes, at most 60 requests a minute; the page reads a snapshot of it every frame |

Thumbnails are not shown yet: Pit Stop has no texture path for pictures (`pit_mods.cpp` leaves images out for the same
reason). Tests: `tests/runtime/test_gamebanana.py` (mock HTTP, real zips, ASan and UBSan); a by-hand run against the
live site builds `t_gamebanana.c` with `-DGB_LIVE` and `gb_http_curl.c`.
