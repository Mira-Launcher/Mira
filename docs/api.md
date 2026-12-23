# API reference

REST over HTTP/1.1 on a Unix socket, never TCP. The default socket is `$XDG_RUNTIME_DIR/mira/mirad.sock`; the `socket_path` setting or `mirad --socket <path>` changes it, and `$MIRA_SOCKET` points the GUI and CLI elsewhere. Routes are registered in `Server::RegisterRoutes` in `src/api/Server.cpp`, and the code wins if this file disagrees.

Bodies are JSON. Errors share one envelope:

```json
{ "error": { "code": "invalid_setting", "message": "scan.delay_s: must be between 0 and 600" } }
```

`code` is stable and meant for code; `message` is meant for people and says what went wrong; it is never empty (a failure with nothing to say gets its code in words). Two optional fields say what to do about it:

- `hint`: one sentence for the user, worded for any client (no CLI commands, no GUI paths).
- `fix`: where the fix is, for a client to turn into a button or a command. `{"kind": "setting", "target": "<dotted key>"}`, `{"kind": "runners", "target": ""}` (install a runner) or `"target": "winetricks"`, `{"kind": "source", "target": "<source id>", "step": "setup" | "login" | "install"}`, `{"kind": "game", "target": "<game id>", "step": "exe" | "data_dir" | "log" | "install" | "winetricks:<verb>"}` (`install`: run its installer with the window shown; `winetricks:<verb>`: install that winetricks verb in its prefix, e.g. `winetricks:vcrun2022` when a crash's log names a missing DLL), `{"kind": "packages", "target": "<feature>"}` (install what `GET /v1/system/packages?for=<feature>` lists), `{"kind": "link", "target": "<url>"}` (a web page to do it on, such as a game's store page; `"step": "setup"` when it's a setup guide), or `{"kind": "download", "target": "<download id>", "step": "service"}` (send that download through the download service, `POST /v1/downloads/{id}/service`).

```json
{ "error": { "code": "no_steamgriddb_key", "message": "searching SteamGridDB needs an API key",
             "hint": "Add a free SteamGridDB API key. Steam games don't need one.",
             "fix": { "kind": "setting", "target": "steamgriddb.api_key" } } }
```

Every `*.failed` event (and `game.artwork_candidates_ready` or `game.artwork_thumbs_ready` with an error) carries the message as `error`, plus its `code` and, when they apply, the same `hint` and `fix`. `job.failed` nests them under `error` instead.

```sh
curl --unix-socket "$XDG_RUNTIME_DIR/mira/mirad.sock" http://localhost/v1/health
```

Long-running work (scans, downloads, installs, winetricks) is a [job](#jobs): it answers `202` straight away, and a client that missed its events can ask `GET /v1/jobs/{id}`. Progress that a job has no steps for, such as an install's progress bar, arrives on the [event stream](#events).

## Jobs

Scans, imports, moving games, removing games, removing a source, bulk metadata refreshes, installs, store and tool setup, Humble downloads, runner downloads, winetricks verbs and choosing artwork are jobs. Their own `*.started`, `*.finished` and `*.failed` events are published as well, for clients that follow one thing. The request checks its input as usual (a bad body is still `400`), then answers `202 {"status": "running", "job": "<id>"}` and does the work in the background. Pass `?job=<id>` (letters, digits, `-`, `_`, up to 64) to name the job yourself, so you can listen for it before the reply arrives.

Events: `job.started {id, kind, target, label}`, `job.progress {id, kind, target, done, total, unit, message}` where the work has steps (with `cancellable: false` once work that can't stop part way has started, and `cancel_loses` once work whose cancel loses something has started), then `job.finished {id, kind, target, result}` or `job.failed {id, kind, target, error}`. `result` is what the endpoint describes as its reply; `error` is the usual `{code, message, hint?, fix?}`, or `internal_error` for a bug in mirad. `kind` is `scan`, `import`, `relocate`, `delete`, `remove_source`, `metadata`, `install`, `update`, `setup`, `download`, `runner`, `tricks`, `artwork`, `achievements`, `saves` or `mod_manager`; `target` is the source, game, store, tool or runner it's about, or empty. Installs, runner downloads and tool setups run a few at a time, and winetricks verbs one at a time.

### `GET /v1/jobs`
`{running, jobs}`: how many jobs are still running, and those jobs as `GET /v1/jobs/{id}` shows them.

### `GET /v1/jobs/{id}`
`{id, kind, target, label, state, done, total, unit, message, cancellable, cancel_loses?, result?, error?}` with `state` `running`, `finished`, `failed` or `cancelled`. The progress fields are the [shared record](#operations); `unit` is `items` once the work has reported. A job a stop was asked for ends `cancelled` (with `error.code` `cancelled`, and a `result` when the work returned one) whatever the work returned, and is announced as `job.failed`. The last 100 jobs are kept, never dropping one still running; an older one is `404 job_not_found`.

### `POST /v1/jobs/{id}/cancel`
Stops a running job: the programs it runs (a store tool, an installer and the Wine processes in its prefix, a download) are killed, and it ends `cancelled`, as `job.failed` with code `cancelled`. Its own failure event (`library.install.failed`, `game.install.failed`, `launcher.install.failed`, `runners.download.failed`, `<tool>.setup.failed`) carries `code: "cancelled"` too. Store tools keep what they downloaded, so installing again resumes, except Steam's and itch.io's: a Steam install cancelled deletes what Steam downloaded, closing Steam while it does, and an itch.io one deletes its download. Such a job carries `cancel_loses`, a sentence saying what cancelling it loses, for the question a client asks first. `{"status": "cancelling"}`; `404 job_not_found`, `409 not_running` once it has ended, or `409 not_cancellable` for one whose work can't stop part way once started (scans, imports, deletes, removing a source, restoring saves, artwork); queued, those can still be cancelled.

## Operations

Everything under way reports progress in one record: `{id, kind, game_id?, state, done, total, unit, message, cancellable}`. `state` is `queued`, `running`, `paused`, `finished`, `failed` or `cancelled`. `done` and `total` count `unit` (`bytes` or `items`); `total` is 0 when unknown, and `done` never goes backwards while it runs. `message` is what it's doing or why it failed, `cancellable` is false once it can't be stopped. `game_id` is the game it's about, when it has one. Jobs, a game's install, downloads and saves work all use it.

### `GET /v1/operations`
`{"operations": [...]}`: the running jobs (`kind` is the job's own, such as `scan`), installs queued or running (`kind` `install`, `id` the game), downloads not yet done or failed (`kind` `download`; `state` `running` for any of its working stages, `paused` for a paused one or one waiting for a password), and saves work (`kind` `saves`, `id` the game, `message` `backing_up`, `restoring`, `syncing` or `uploading`). Hidden games are left out while locked.

## Health

### `GET /v1/health`
`{"status": "ok", "api": 2, "version": "0.21.3", "commit": "<sha>", "settings_problems": []}`. `api` is an integer bumped on a breaking change; the CLI reports a daemon that doesn't match its own. `version` and `commit` name the build (`commit` is empty for a build outside a git checkout): the GUI replaces a running mirad built from anything other than itself, since an update or reinstall leaves the old one running. `settings_problems` is what `settings.toml` held at start that isn't used, each as `"key: why"` (a value of the wrong kind, which went back to its default, or a key no setting reads, which was dropped; the file as it was is kept beside it). A hand edit made while mirad runs reports the same as a persistent `notification` event instead.

## Settings

Stored in `settings.toml`, which holds only the settings that were set: every other one reads its default, so a changed default reaches everyone who never picked a value. Every key is declared once in `src/config/Schema.cpp`.

### `GET /v1/config[?reveal=1]`
Every setting at its current value, plus `secrets_set`, `library_folders` and the `frontend` table. `library_folders` is every folder Mira watches for games and apps, as written: Games and Applications in each of `mira_folders`, then `other_folders`. A secret (`is_secret` in the schema, such as `steamgriddb.api_key`) reads as `""`, and `secrets_set` lists the secrets that have a value, so a dump of the config never carries them; `?reveal=1` returns them as stored (`mira config get` uses it). Writing one is a plain `PATCH`, and a reset clears it. The `frontend` table is what the backend stores without interpreting: `frontend.toml`, with the window state the GUI sets as it's used (sizes, sort, last filter, `onboarded`, `source_imported_at`) merged in from `mira.db`.

### `GET /v1/config/schema`
Every setting in display order:

```json
[{ "key": "scan.debounce_ms", "label": "Wait before scanning a new folder", "type": "an integer",
   "default": 3000, "scope": "global", "category": "Scanning", "group": 0,
   "group_label": "Scanning",
   "doc": "How long a new folder must stay unchanged before Mira scans it.",
   "minimum": 0, "maximum": 600000 }]
```

`category` is the settings section. Within it, settings sharing a `group` number belong together under the title `group_label`. Labels and group titles are in sentence case. `scope` is `per_game` when a game can override the setting and `game_only` when it only exists per game. Optional fields, present only when they apply: `game_doc` (help text for a game's own settings, used instead of `doc`), `one_of` (enum values; for `stream.server`, `""` and the computers paired in Moonlight, read when asked), `option_labels` (what a screen calls each of `one_of`, in the same order), `choices` (for an array whose items are each picked once from a list: `[{"value", "label", "doc"}]`, plus `pair`, the value in the `paired_key` list that goes with it, and `needs_pair` when it only does anything while that pair is chosen), `shown_in` (a key whose row this one belongs inside, as a script's ready-made steps sit in its box), `paired_key` (the list whose choices pair with this one's), `depends_on` (`{"key", "value", "fold"}`: the setting this one only matters with; while `key` doesn't hold `value`, or without `value` while it's off, empty or 0, a screen greys this one out, or folds it away when `fold` is true; a game's own settings follow the game's value), `minimum`/`maximum`, `unit` (what a number counts, such as `"s"`, `"MB"`, `"ms"`, `"min"` or `"days"`, left out of the label so a screen can show it beside the value), `zero_text` (what a screen shows for 0 when 0 means something, such as `"Automatic"`), `warning` (a setting that can lose data or break things: what a change away from the default does, for a screen to ask before it takes), `item` and `item_label` (settings of one group that belong to one thing, such as an emulator, a store or a download, which a screen can show as one row named `item_label` that opens them; their labels read under it, as "Program" or "Install folder"), `applies_to` (for a `per_game` or `game_only` setting that only some games can use: `sources`, `except_sources`, `platforms` and `runners`, each a list the game's source, platform or runner kind must be in, or not in; [a game's settings](#get-v1gamesidconfig) say the result as `applies`), `is_secret` (mask the value), `is_runner_ref` (offer a runner picker), `runner_kinds` (the runner kinds that picker lists, such as `["native"]`, and `auto` only when it's the setting's default; without it, every runner and `auto`), `link` (a web page where the user gets the value, e.g. an API key page), `keywords` (extra search terms such as abbreviations, space-separated), `group_window` (the group holds rarely changed values, best shown as one row that opens them in a window), `group_resettable` (the group's values make sense to put back to their defaults together, so a screen can offer one reset for the group), `config_only` (kept off settings screens: a value few people should touch, set in `settings.toml` or with `mira config`), `path` (`"folder"` or `"file"` when the value, or each item of an array, is a path on this computer, so a screen can offer a picker) and `source` (the source the setting belongs to, e.g. `"steam"` or `"ubisoft"`, so a screen can gather one source's settings together).

### `PATCH /v1/config`
Sets any subset of settings, nested like `GET /v1/config`, plus an optional `frontend` key, merged into `frontend.toml` as a JSON merge patch (a `null` value deletes that key). The whole patch is validated first; one bad value means nothing is applied.

### `POST /v1/config/reset[?key=<dotted.key>]`
Resets one key, or everything when `key` is left out.

## Games

Stored in the library database, `mira.db`. A game's `id` is a readable slug such as `celeste`, or `celeste-2` on a clash.

### `GET /v1/games[?status=][&tag=][&include_hidden=true]`
Lists games, optionally filtered by `status` (`setting_up`, `ready`, `not_set_up`, `missing`) and by tag, matched ignoring case. Games tagged `hidden` are left out unless `tag` is given, so `?tag=hidden` lists only those, or `include_hidden=true` is, which lists them alongside the rest.

### `GET /v1/games/{id}`

```json
{
  "id": "celeste", "install_path": "/home/x/Games/Celeste", "name": "Celeste",
  "status": "ready", "reviewed": false, "platform": "native",
  "source": "scan", "exe_path": "Celeste", "args": "", "working_dir": "", "runner_ref": "",
  "data_dir": "", "runner_config": {}, "overrides": {}, "last_error": "",
  "created_at": 0, "updated_at": 0, "last_played_at": null, "play_seconds": 0,
  "env": {}, "candidates": [], "tags": [], "running": false, "setup": "",
  "art": {"cover": "18f3a2c07d4e1b00-2c41"}
}
```

- `running` is whether Mira is tracking a process for the game right now. Every game record the API returns or an event carries has it.
- `tools` lists the game's [tool options](#launch-options) open right now, `[{id, name}]`, empty when none is. Opening or closing one publishes `game.updated`.

- `art` lists the art slots Mira has an image cached for, each with a version: `{"cover": "18f3a…-2c41", "hero": "…"}`. A slot left out has no image, so `GET /v1/games/{id}/artwork` for it would 404. The version changes whenever the slot's image does, so a client can keep its copy until then. Every game record has it, and so do `game.metadata_ready`, `game.metadata_failed` and `game.artwork_selected`.

- `store_url` is the game's page on the store it's from, when there is one: Steam's from its appid, itch's and GOG's from the store's last listing (`GET /v1/library`). Left out otherwise.
- A Steam game's `status` reads `updating` while Steam downloads or applies an update (it still launches, through Steam). `update_waiting` is true while Steam has one queued but not started, and `play_updates` too when the game launches through Steam, which installs the update before starting it. Left out otherwise; updated with each Steam scan.
- `owned_by_other_account` is true for a Steam game whose manifest's `LastOwner` is another account than the selected one (`steam.steamid64`, or the last signed-in): a family-shared game. Left out otherwise; updated with each Steam scan.

- `reviewed` turns true once someone changes or confirms the game.
- `setup` says what a `not_set_up` game waits on: `confirm` (the user's answers), `install` (its installer, at `exe_path`) or `failed` (see `last_error`). Empty for any other status. Every game a scan, the watcher or an import adds waits for `confirm` or `install`; a store's games don't.
- `candidates` lists every executable the detector considered.
- `runner_config` belongs to the runner named by `runner_ref`.
- `default_runner`, on this call only, is the `kind:name` the game would run with if `runner_ref` were empty (its source's runner, else `default_runner.*`, with `auto` resolved to a kind), so an editor knows whose options to show for "Default runner".
- `files_kept_by`, on this call only, is set when the game's store or launcher tracks its files, saying who (`"Steam keeps track of them"`), so its folder can't be pointed elsewhere with `install_path`.
- `identity`, on this call only, is which game Mira takes this one for: `{"store", "store_id", "steam_appid", "steam_from", "umu_id", "title", "exe_title"}`, each left out when not known. Art, ProtonDB, reviews, saves, protonfixes, anti-cheat and the Proton picked all follow it. `store` and `store_id` come from where it was imported (umu's store names: `steam`, `gog`, `egs`, `amazon`, `humble`, `itchio`, a launcher's), else a `goggame-<id>.info` in its folder, which an offline GOG installer leaves. `steam_appid` comes from, first that has one, `steam_from`: `override` (its `metadata.steam_appid`), `steam`, `file` (a `steam_appid.txt` beside its exe or in its folder), `umu` (the umu database by store id, else by exact title when only one game has it: GOG's name for it, its own, then `exe_title`, the ProductName in its exe's version info; apps don't match by title) or `name` (the Steam game of one of those names that its last metadata fetch found, with `metadata.steam_by_name`; a match is dropped when the installed folder is under a quarter of the disk space Steam's minimum requirements ask for, and at least 2 GB short, as a demo or another game of that name would be). `umu_id` is what a Proton run sets as `GAMEID`, with `STORE` from `store`, unless `runner_config.gameid`/`store` say otherwise (`gameid: "none"` turns it off). `umu.match` turns the umu database off; it is downloaded from `umu.database_url` when Mira starts and its copy is over a week old.
- `protonfix`, on this call only, for a Proton game that an installed build has a protonfix for: `{"gameid", "applies": true, "build"}` when its own build has it, else `{"gameid", "applies": false, "fixed_in": "proton:<name>"}`, a build to switch to.
- `proton_log`, on this call only, is the newest Proton log `launch.proton_log` had written, as a path.
- `runner_config.auto_picked` is true when the pinned build was picked by `auto`, not by hand. `auto` picks a Proton build that has the game's protonfix first, then the Proton Steam's own Steam Play config picks for its Steam appid when that's installed, then the usual order. A game picked by `auto` moves to such a build when it next launches; choosing its runner by hand clears `auto_picked`, and its runner is never changed again.
- `data_dir` is the game's prefix.
- `download_links` are the links the game was [downloaded](#downloads) from, `[]` for one that wasn't. They're kept when it's removed, so it can be [downloaded again](#post-v1removed-gamesiddownload).
- `stream` is there when the game can be streamed from the computer in `stream.server`: `{server, app, only, reachable, play, last}`, with `app` its name there, `only` true when it isn't installed on this computer, `reachable` false when the server didn't answer when last asked, `play` true when a launch that doesn't say where streams it, and `last` true for the game streamed last, which a lost connection may have left running there.
- `store_update` is the name of a newer build on the game's store than the one installed (`"Celeste 1.4"`), empty when it's up to date or its store isn't checked: itch.io's (see [itch.io](#itchio)), Epic's (`legendary list-installed --check-updates`) Amazon's (`nile list-updates`, which names no version: `"New version"`) and GOG's (the `buildId` in the game's `goggame-<id>.info` against GOG's build list; only a game on the main branch, which gogdl updates to, not a beta) are. [`POST /v1/library/update`](#post-v1libraryupdate) installs it.
- `installer_dir` is the folder the game's installer was in, once the game was installed somewhere else (usually its prefix). A scan treats that folder as this game's and doesn't add it again.
- `library_link` is the game's link in a library folder when it's [sorted by tag](#folders-by-tag) but installed inside its prefix; empty otherwise. `folder_tag`, `sort_root`, `folder_tags` and `folder` are described there too.
- `source` says where the game came from: `scan`, `manual`, `steam`, `lutris`, `epic`, `gog`, `itch`, `amazon`, a launcher id, and so on. That source owns the fields it writes on a re-import.

### `PATCH /v1/games/{id}`
Changes any of `name`, `exe_path`, `args` (one command line: arguments are split on spaces, and quotes keep one together, as in `--save "C:\My Games"`), `working_dir`, `runner_ref`, `data_dir`, `platform` (`windows`, `native` or `web`; anything else is `400 invalid_body`; a game turned `windows` or `web` without a `data_dir` gets one under `prefix_root` (or, on another disk, that disk's [prefixes folder](#library-folders)), and a ready one becomes `setting_up` while a `provision` [job](#jobs) sets up its prefix or browser, then `ready` or `not_set_up` with a `game.updated`; a game turned `native` keeps its `data_dir`, so turning it back reuses the prefix, unless the patch has `"drop_prefix": true`: then a `delete` [job](#jobs) backs up its saves from the prefix (reason `before_native`, pinned) and only then deletes the prefix and clears `data_dir`, publishing `game.updated`; a failed backup fails the job and keeps the prefix, and a Steam game's or a shared prefix is never dropped; a new `exe_path` turns a Windows game native when it's a Linux program, and a native one Windows when it's an `.exe`, `.msi`, `.bat` or `.cmd`; a game turned into a web game or out of one drops a `runner_ref` of the other kind unless the patch sets one, as does a game turned native or Windows), `runner_config` (merged), `env` (merged, `null` removes a key; variables the game's store or launcher needs, while the user's own go in its `launch.env` override), `tags` (replaced), `launch` (merged by key, so only `options`, `default` or `only` need be sent; `options` is replaced whole, see [Launch options](#launch-options)) and `folder_tag` (in a library folder sorted by tag, a change to either can move the game, see [Folders by tag](#folders-by-tag)). `install_path` points the game at the folder its files were moved to outside Mira, moving nothing: it must hold the game's program (`400 exe_not_found`), an emulator's game is its new file, and a game whose store or launcher tracks its files (Steam, Epic, GOG, itch.io, Amazon, a store launcher's games) is `400 store_managed`; a prefix inside the old folder follows, a missing game is found again, and in a library folder its tags follow the new place as when it's [moved by hand](#library-folders) (`409` while it runs). A new `name`, or a new `metadata.steam_appid` or `metadata.steamgriddb_id` through `/config`, fetches the game's art and store info again. An `exe_path` given relative but outside the game's folder (`../Applications/Eden.AppImage`) is stored absolute, here and in `POST /v1/games/manual`, so it survives a move. Any change marks the game `reviewed`; `{"reviewed": true}` confirms a game without changing anything else. Overrides go through `/config` below. Publishes `game.updated`.

### `PATCH /v1/games`
Changes many games in one request, for a multi-select:

```json
{ "ids": ["celeste", "hades"], "add_tags": ["hidden"], "remove_tags": ["favorite"],
  "config": { "desktop_entries.enabled": false } }
```

`ids` is required; the rest are optional. `"folder_tag": "RPG"` picks that tag as each game's folder (adding it if missing; `""` goes back to `tags.folders`' order, see [Folders by tag](#folders-by-tag)). `config` takes the same overrides as `PATCH /v1/games/{id}/config`, and a bad key rejects the whole batch. Unknown ids are skipped. Returns `{"games": [...]}` with only the games that changed, and publishes one `games.updated` event for them all. Unlike `PATCH /v1/games/{id}`, it doesn't mark games `reviewed`.

### `POST /v1/games/manual`
Adds a game from any path:

```json
{ "install_path": "/abs/path/to/folder", "exe_path": "relative/Installer.exe",
  "name": "My Game", "platform": "windows", "is_installer": true }
```

`install_path` and `exe_path` (relative to `install_path`) are required. `name` defaults to the cleaned folder name, or the file's own name for an AppImage, and `platform` to `windows` for `.exe`, `web` for `.html`, else `native`; a `platform` other than those three is `400 invalid_body`. `is_installer` stores the game `not_set_up`, waiting on `install`. `app: true` tags it `app`. A Windows or web game is returned `setting_up` while a `provision` [job](#jobs) sets up its prefix or browser, then becomes `ready` or `not_set_up` with a `game.updated`. Adding the same `install_path` and `exe_path` again updates that game, and so does another program in its folder. An AppImage is a game of its own, so each AppImage in one folder is a separate game. Returns the game and publishes `game.added` or `game.updated`.

### `DELETE /v1/games/{id}[?delete_files=true][&delete_prefix=true][&delete_metadata=true][&purge=true][&delete_saves=true]`
Removes the game from the library. Nothing on disk is touched unless asked:

- `delete_files` removes `install_path`, and with it the prefix Mira made for the game (`data_dir` inside `prefix_root` or another disk's prefixes folder) unless another game uses it: a game that's gone takes its prefix along.
- `delete_prefix` removes `data_dir`, also on its own.

Before a prefix is deleted, the game's saves in it are backed up (reason `before_delete`), unless `delete_saves` deletes its backups too; a backup that fails keeps the game.
- `delete_metadata` forgets the game entirely: its fetched info, the art the user picked and its kept record (below).
- `purge` does all three.
- `delete_saves` removes its [save backups](#saves), which are the user's own data: `purge` keeps them. Only the game's folder inside the backup folder is deleted. Ignored when `delete_files` hands a Steam game to Steam's uninstall.

A removed game keeps a small record of what the user set on it: its name, exe, arguments, runner, prefix path, folder tag, overrides, environment, launch options and tags. A game added again under its id (a store game installed again) or found again where it was (`install_path`, and the exe for an AppImage or desktop entry) takes the same id back with that record, and its play history. A kept prefix that's still there becomes its prefix again, saves and all. A store game's fetched info stays for its store's Not installed list; any other game keeps only its cover and the art the user picked.

Files are only deleted when they resolve inside a library root, a store's install root (`epic.`, `gog.`, `itch.`, `amazon.install_root`) or the game's own prefix, and prefixes inside `prefix_root` or another disk's [prefixes folder](#library-folders). A `desktop-entry` game's files belong to another app and are never deleted, though a prefix Mira made for it can be. A game's own folder outside them (plan kind `outside`) is deleted too, but only when it's under home or a mounted drive and is neither a drive itself, one of home's own folders (Documents, `.local`), nor one holding a Mira folder. An emulator's game loses its file and the files a `.cue`, `.gdi` or `.m3u` names. A game that left its installer in a library folder (`installer_dir`) loses that folder too, so a scan doesn't add it back; its prefix stays unless `delete_prefix`. For Epic, Amazon and itch.io games, `delete_files` uninstalls through `legendary`, `nile` or butler so the store's records stay correct. A game run from an AppImage loses just the AppImage; for any other game, a folder that also holds another game or a library root isn't deleted (`shared_folder`). A program the game only runs (see relocate below) is never deleted. Publishes `game.removed`.

A [mod manager](#mod-managers) on the game is purged, as `DELETE /v1/games/{id}/mod-managers/{manager}` does, from whichever of the game's folder and prefix stays: with `delete_files` alone its mods, downloads, instance and registry keys go from the prefix; with `delete_prefix` alone Vortex's deployment comes out of the game's folder and the files it set aside go back. `409 mod_manager_open` while it's open for the game; a failed purge (`purge_failed`, `prefix_busy`) keeps the game. Removing a game from the library only leaves both as they are.

For a Steam game, `delete_files` uninstalls it from Steam without Steam's prompt: its manifest, files, shader cache, Workshop items and compatdata are removed while Steam is closed, and Steam is restarted as it was (see the Steam install below), all games of a batch in one restart. A Steam that isn't running isn't started. Steam's own uninstall prompt (`steam://uninstall/<appid>`) opens instead when restarting it isn't safe now (a Steam game running, Flatpak, no saved sign-in, Steam in use for 5 minutes...) or the manifest names no plain folder. The job's result is `{"handed_to": "steam"}`. The game leaves the library as below once its files are gone; if Steam's prompt is cancelled, nothing changes. `delete_prefix` is ignored for Steam games.

With `delete_files`, `delete_prefix` or `purge` it is a [job](#jobs) (deleting can take minutes) whose result is `{}`, failing with the error that kept the game; otherwise it answers `{}` straight away.

While `epic.sync_playtime` is on, playtime syncs with Epic's library service, with legendary's session (renewed through `legendary status` first when it expired). An Epic import (`POST /v1/stores/epic/import`) reads Epic's total for each installed game and adds what Epic counted since the last import (the Epic Games Launcher, other computers); the first time, a game takes Epic's total when it's higher than its own `play_seconds`. After each session of an Epic game, Mira sends Epic that session in minute-long pieces, as the Epic Games Launcher does, and leaves it out of what the next import adds; a send that fails is tried again on the next import. Sessions from before a game's first import with the setting on aren't sent. Epic gives no last played date. GOG offers playtime only to a signed-in browser session, so a GOG game's is Mira's own.

A store import (`POST /v1/steam/scan`, `POST /v1/stores/{id}/import`) also removes a game the store no longer lists as installed whose files are gone while the folder they were in is still there: it was uninstalled in the store's own client. It keeps its record and publishes `games.removed`. A game whose folder is gone too (a disk that isn't mounted) is marked `missing` instead.

### `POST /v1/games/delete`
The same for many games: `{"ids": [...], "delete_files"?, "delete_prefix"?, "delete_metadata"?, "purge"?, "delete_saves"?}`, flags as above. A folder shared only by games removed together is deleted; one another game still uses isn't (`shared_folder`). A game whose files or prefix can't be deleted stays in the library. Unknown ids are skipped. Steam games with `delete_files` go to Steam's own uninstall, one dialog each. A [job](#jobs) whose result is `{"removed": [ids], "handed_to_steam": [ids], "failed": [{"id", "error": {...}}]}`, with each error shaped like the error envelope, and publishes one `games.removed` event with the removed `ids`.

### `POST /v1/games/removal`
What removing each game can delete, to show before asking: `{"ids": [...]}` answers a list, in order and without unknown ids, of `{id, name, kind, tool, files, files_in_prefix, folder_is_prefix, prefix, prefix_shared_with, saves}`:

- `kind`: `steam` (Steam's own uninstall takes it), `store` (its store's tool, or Mira for GOG, deletes `files`), `folder` (in a Mira folder, an emulator's ROM folder included, so a client deletes `files` with it), `outside` (the game's own folder outside them, which a client deletes only when asked) or `external` (another app's files: a desktop entry, Lutris, a launcher's game; only `delete_prefix` does anything).
- `tool`: who deletes a store game's files (`Steam`, `Legendary`, `Nile`, `butler`, `Office`), `""` for Mira.
- `files`: the folder, AppImage or ROM `delete_files` removes, `""` for `external`. `files_in_prefix` is the same as the game sees it (`C:\Games\X`) when it's installed inside its prefix, else `""`. `folder_is_prefix` is true when the folder is the prefix itself, so `delete_files` removes the prefix.
- `prefix`: the prefix Mira made that `delete_files` (or `delete_prefix`) removes, `""` when there's none (Steam games, a prefix Mira didn't make). `prefix_shared_with` names another game using it, which keeps it (`shared_prefix`).
- `saves`: the folder of its save backups that `delete_saves` removes, null when it has none.

### `GET /v1/removed-games`
Removed games that left something on disk or can be downloaded again, or every removed game with `?all=true`: `[{id, name, source, tags, removed_at, play_seconds, last_played_at, art, install_path, exe_path, prefix, prefix_bytes, saves_bytes, download_links}]`, newest first. `source` is the game's as it was (`scan`, `manual`, `epic`); `play_seconds` and `last_played_at` (`0` if never) come from its play history; `art` is the kept art's versions, as on a game, served by `GET /v1/games/{id}/artwork`: a removed game keeps its cover and any art the user picked. `install_path` and `exe_path` are `""` unless the game's files are still there, to add back with `POST /v1/games/manual` (which takes its record back). `prefix` is its kept prefix, `""` when none; `saves_bytes` its [save backups](#saves). `download_links` are the links it was downloaded from, `[]` when it wasn't.

### `POST /v1/removed-games/{id}/download`
Queues a removed game's `download_links` as a [download](#post-v1downloads) under its name, into the Mira folder its files were in (else the default one), and answers `201` with the download, whose `game_id` is the game's id. The game found in what it downloads comes back as this one, with its kept settings and play history. Asked again while that download is unfinished, it answers `200` with it instead of queuing another, starting it again when it failed. `404 not_removed`, `409 game_in_library` when it's been added back, `409 no_download_links` when it wasn't downloaded from links, and the errors `POST /v1/downloads` gives.

### `POST /v1/removed-games/forget`
Body `{"ids": [...], "history"?: bool}`. Forgets each removed game: deletes its kept prefix and save backups, its fetched info and its record, and its save sync state, so it leaves the list. Its play history stays unless `history` is true; its own files stay when they're still there. A [job](#jobs) (kind `delete`) whose result is `{"forgotten": [ids], "failed": [{"id", "error": {...}}]}`, each error shaped like the error envelope, with `not_removed` for an id that isn't a removed game (or is hidden while hidden games are locked), `game_in_library` for one added back, and the error of a prefix that couldn't be deleted. Publishes `removed_games.forgotten`.

### `POST /v1/games/removal/sizes`
The sizes behind those plans, as a [job](#jobs) since big folders take a while: `{"ids": [...]}`, result `{"<id>": {"files": bytes, "prefix": bytes, "saves": bytes}}`. For a game installed inside its prefix, `prefix` is the rest of it. `saves` counts a file shared between backups once.

### `GET /v1/games/{id}/config`
Every setting as it resolves for this game, with the layer it came from:

```json
{ "launch.gamemode": { "value": true, "layer": "game", "overridable": true },
  "other_folders": { "value": [], "layer": "default", "overridable": false } }
```

Each overridable setting also has `applies`: whether this game can use it at all, from the schema's `applies_to` (a Steam setting is false for a GOG game, `launch.follow_system_theme` for a native one). A secret's `value` is `""`, as in `GET /v1/config`, and its `set` says whether one is set.

### `PATCH /v1/games/{id}/config`
Sets or removes (`null`) this game's overrides as a flat `{"dotted.key": value}` body. A value equal to the global one stays as an override, so later global changes don't move the game. Only `per_game` keys are accepted, and nothing is applied if any key fails.

### `POST /v1/games/{id}/launch`
Resolves `runner_ref` (or the platform's `default_runner.*`) and starts the game. A Microsoft 365 app takes an optional body `{"files": ["/absolute/path", ...]}` and opens those documents, also while it's already running (`400 files_unsupported` for anything else); its desktop entry declares the file types it opens and passes them on. `409 not_set_up` or `409 not_ready` when it can't run, `409 game_busy` while it's being moved or its files deleted (a move or delete likewise waits for no launch and fails with `game_busy` or `game_running`). While its saves are being backed up or synced, as just after it exits, the launch waits for that to finish first (`game.saves_activity` says it's going on), except for an upload to a [remote](#your-own-remote) of saves already copied aside (`uploading`): those are the newest, so the game starts at once without syncing first while the upload goes on; mirad stopping meanwhile answers `503 shutting_down`. A Windows or web game a missing runner kept from being set up is provisioned again first; still without one, the launch answers `409` with the runner's own error (an HTML game with no browser: `missing_packages`, fix `{"kind": "packages", "target": "browser"}`; on an image-based system, Bazzite, Silverblue or SteamOS, `missing_browser` with fix `{"kind": "link", "target": "https://flathub.org/apps/org.chromium.Chromium"}`). A web game opens in a browser window of its own, served from its folder on `127.0.0.1` at a port picked from its id, so its saves stay under one address; `409 web_port_busy` when another program has that port. The browser is one on `PATH` or one installed from Flathub (Chromium, ungoogled-chromium, Brave, Chrome, Edge, Vivaldi, Firefox, LibreWolf, Floorp, Waterfox, Zen), Chromium's family first; a Flatpak runs as `flatpak run --filesystem=<its profile> <app id>`, and stopping the game stops the Flatpak instance it started, never another. With only Firefox's family installed, it's `409 chromium_suggested` (fix `{"kind": "packages", "target": "chromium"}`, or the Flathub link on an image-based system) until `runners.browser_firefox` is on, which plays it in Firefox's plain window instead.

- `command_wrappers` are prepended in order, first outermost. Each entry is split on spaces, so `"gamescope -W 1920 -H 1080"` is one entry. A wrapper missing from `PATH` fails with `400 wrapper_not_found`.
- `launch.env` applies under the runner's environment: Settings' list, or the game's own once it has one (an override replaces the list, it doesn't add to it). The game's `env` holds only what its store or launcher needs (Amazon's SDK paths, Battle.net's DLL overrides) and wins over both.
- `launch.pre_script` runs through `sh -c` before the game and blocks the request. A non-zero exit fails with `409 pre_launch_failed` and the script's output.
- `launch.post_script` runs after the game exits, however it exits. Its result is only logged.
- Either script can be the path of a script file (`~` allowed): an executable one runs as itself, any other through `sh`.
- `launch.pre_steps` (`steam-invisible`, `performance-profile`) run after `launch.pre_script`, and `launch.post_steps` (`steam-online`, `restore-power-profile`) after `launch.post_script`, wherever that runs; labels, help and pairs are in the schema's `choices`. A failing step is only logged and never cancels the launch, and a failing `launch.pre_script` cancels it before any step starts. A Steam handoff without `steam.track_process` (on by default, set in `settings.toml`) runs no pre-launch steps, since nothing would run the post-exit ones; a game Mira finds running that it didn't start runs only its own post-exit script.
- `launch.gamemode` registers the game with GameMode for its lifetime, including the processes it hands off to (a launcher or updater that starts the real game and exits).
- `display.hdr` and `display.resolution` (`WIDTHxHEIGHT` or `WIDTHxHEIGHT@HZ`) change the primary monitor through `kscreen-doctor` before the game starts, on Plasma under Wayland: HDR (with wide color gamut) on, and the size's nearest mode, or its fastest without a rate. They're put back when the last game that changed them exits; what to put back is kept in `mira.db` first, so a mirad that dies meanwhile restores it at its next start. A monitor that can't do HDR, a missing mode or another desktop is only logged, and the game still starts. `display.hdr` also sets `PROTON_ENABLE_WAYLAND`, `PROTON_ENABLE_HDR` and `DXVK_HDR` to 1 unless the env has them. While one game holds the monitor, another starting keeps its settings.
- `gamescope.enabled` runs a game Mira starts itself (not through Steam) inside gamescope, full screen at the primary monitor's size and refresh when it's known (`-W -H -r`), at `gamescope.game_size` (`-w -h`) with `gamescope.upscaler` (`-F`), `gamescope.fps_limit` and `gamescope.args`; inside `command_wrappers`. Without gamescope installed the launch fails with `gamescope_missing`.
- An Epic game gets Epic's sign-in arguments from `legendary launch --json` (online, else `--offline`, up to `epic.signin_timeout_s`, default 10, each), so it can reach Epic's services and unlock achievements. When legendary gives none, the game starts without them and the daemon log says why. The exchange code in them is masked in the game's log and never appears in an event or reply, and legendary's ownership token file is deleted when the game exits.
- A GOG or Epic game's [cloud saves](#cloud-saves) are synced first, while `saves.enabled` and `saves.cloud` are on. Saves changed both here and in the cloud refuse the launch with `409 saves_conflict` (fix: the game's saves) and publish a persistent `notification`; the body's `"saves": "keep_local"` (upload this computer's), `"use_cloud"` (download the cloud's, after a backup; with `"saves_leaf"`, one of the `leaves` a cloud check lists, when devices saved apart) or `"skip"` (no sync) settles it for this launch, anything else is `400 invalid_body`. A cloud that can't be reached, or takes over `saves.cloud_timeout_s` (default 20) to answer, lets the game start with the saves here; a download already under way is let finish. With `saves.sync_before_play` off (for the game, or in Settings) there is no check before playing and the game starts with the saves here; the sync after play still uploads, and saves that changed elsewhere meanwhile become a conflict rather than being overwritten. A `saves` choice in the body still applies.
- `"where"` in the body picks the computer: `"here"`, or `"stream"` to play it from `stream.server` through Moonlight; anything else is `400 invalid_body`. The choice is kept (`stream.play`) for launches without one, unless the copy here can't be played or the server is out of reach; a launch with `option` or `files` and no `where` always runs here. With `"served": true`, as `mira stream-serve` sends, it isn't. A streamed game starts Moonlight and nothing else of the above: no scripts, runner, display change or saves, which are the server's to look after. Stopping it, or closing the stream, quits the game there; a lost connection leaves it running. `409 not_on_stream_server` when the server doesn't have it, `409 moonlight_missing` without Moonlight (fix: a link to its setup guide), `409 not_installed` for `"here"` when only the server has it.
- A game whose saves Mira keeps and that has no backup yet gets one first (reason `first`), so even its first session can be undone.
- While `gog.comet` is on for a GOG game, [comet](https://github.com/imLinguin/comet) starts before it, standing in for GOG Galaxy so the game's achievements unlock. One comet serves every running GOG game and is stopped once none is running; its output goes to `logs/comet.log`. It signs in with gogdl's sign-in, which it reads through a link, never from its command line. Signed out of GOG or without comet, the game starts without it and the daemon log says why.
- While `epic.eos_overlay` is on for a Windows Epic game, its prefix is pointed at Epic's EOS overlay before it starts, signed in or not, since the overlay hands it nothing; some games need it to finish signing in. Turned off, the game's prefix is pointed away from it. Without Mira's copy of the overlay, a prefix is left as it is.

The game runs under `mira-run`, which owns the scripts, the game's output log and the session record, so a session survives `mirad` restarting. If `mira-run` is missing, the game is started directly without a session record or log.

The reply's `tracked` says whether `game.state` events will follow. It is false for a Steam game under `steam.launch_mode: "steam"` (the default), which is started through `steam -silent -applaunch <appid>` (`-silent`, on unless `steam.launch_silent` is off, keeps a Steam that wasn't running from opening its window). With `steam.track_process` on, Mira still finds the game's process by its `SteamAppId`/`SteamGameId` and records playtime, but gets no exit code. `steam.launch_mode: "direct"` runs the game through Steam's Proton build and prefix with full tracking, but needs `exe_path` set by hand. `warning`, when present, is a sentence to show the player: the game's anti-cheat doesn't run on Linux, so online play may not work (AreWeAntiCheatYet says `Broken` or `Denied`). With `launch.proton_log` on, Proton writes a log of each run into the game's own folder of logs.

Launching a store launcher game (Battle.net, Ubisoft, EA) asks the launcher to start it and tracks the game's own processes. The game's environment, GPU, HDR, MangoHud and shader cache settings apply, and when it starts the launcher also gamescope, `gamemoderun` and `command_wrappers`; the display switching and Proton options mira-run applies don't.

#### Launch options
A game's `launch` holds other ways to start it and programs that run beside it, such as a mod manager or a deck tracker:

```json
{ "default": "olympus", "only": false,
  "options": [{ "id": "olympus", "name": "Olympus", "mode": "play", "exe": "/home/me/Olympus/olympus", "args": "", "native": true }] }
```

- `mode` `play` starts the option instead of the game's own program, however the game's source would start it, tracked as the game (its time counts as playtime). `alongside` starts with every tracked launch of the game and is stopped when the game exits. `tool` is opened by itself in a systemd scope of its own: not a play session (no playtime, no `game.state`), but listed in the game's `tools` while anything in that scope runs, so a launcher that starts the real program and exits still counts. Tools opened before mirad restarted aren't listed.
- `exe` is absolute or relative to `install_path`. `{game_dir}`, `{game_exe}` and `{prefix}` in `exe` or `args` are filled in, as `Z:\...` Wine paths in the args of an option run in the prefix.
- A Windows game's option runs with the game's runner and in its prefix (Steam's own Proton and prefix for a Steam game), unless `native` is set, without waiting for what already runs there (Proton's `run` verb). Any other game's runs as a Linux program.
- `sign_in` (optional, `play` only): whether the option starts with the store's sign-in, as the game's own program does: Epic's sign-in arguments, which hold a single-use credential. Unset, it does when `exe` is inside `install_path` (another program of the game, such as its DirectX 12 build), and doesn't for a program elsewhere, such as a mod manager, which can't use the code before it expires. GOG's comet runs beside every play option either way, since it hands the program nothing.
- `default` is the `play` option Play starts with no option named; empty for the game's own program. `only` asks a client to offer nothing else. `id`s are made from the name when missing; `game` is reserved for the game's own program.

`POST /v1/games/{id}/launch/options` adds one option, `{name, exe, mode?, args?, native?}`, and leaves the others as they are, so a client adding one never brings back another that was removed meanwhile. An option with the same `name` and `exe` is not added twice. Answers the game, as `PATCH` does; `400 invalid_body`, `404 game_not_found`.

The launch body's `"option": "<id>"` picks one (`"game"` for the game's own program); `404 launch_option_not_found` for an unknown one, `400 alongside_option` for an alongside one. A `tool` answers `{"status": "opened", "tracked": false}`, or `500 cgroup_unavailable` without a systemd user session, as a game would.

### `GET /v1/games/{id}/sessions?limit=`
`{"sessions": [{"started_at", "ended_at", "duration_seconds", "exit_code", "signal", "incomplete"}, ...]}`: the game's finished play sessions, newest first, at most `limit` (default 50; `400 invalid_param` unless a whole number, 1 or more). `incomplete` is a session mirad restarted during, so how it ended is unknown. Removing the game keeps them, so its play time comes back if it is added again.

### `GET /v1/games/{id}/log?lines=`
`{"lines": [...]}`: the last `lines` (default 200; `400 invalid_param` unless a whole number, 1 or more) lines of the game's log, which holds its output plus `mira-run`'s own notes, or its last installer run's output (see install below). Only the last 4 MB of the file is read. A game with no log returns an empty list. Each launch rotates the log to `.log.1`, unless it is over `launch.log_max_mb`.

### `GET /v1/logs/{channel}?after=&lines=`
A live log, one per task so two running at once don't mix. Channels: `daemon` (mirad's own output), `game:<id>` (the game's log file, as above), `setup:<source>` (a launcher's install or a store tool's download), `install:<source>:<ref>` (a store title's install or update) and `runner:<kind>:<name>` (a runner download). Reply: `{"lines": [...], "next": N, "active": bool}`. Send `next` back as `after` to get only what came since; with no `after` the last `lines` (default 300) are returned. `active` is whether the task is still writing. A channel nothing has written to is an empty list. `400 invalid_param` for a bad `after` or `lines`. Non-game channels are kept in memory (the last 4000 lines) and start over when the task starts again.

### `POST /v1/games/{id}/stop`
Sends SIGTERM to the game's process group and every process in its prefix, then SIGKILL after `launch.stop_timeout_s`. Proton games leave the group early, so the prefix is what reaches them. If the game isn't running but has tools open, closes them instead (`{"status": "stopping"}`). A launch still syncing the game's saves ends before the game starts, failing with `launch_stopped`. If neither is, returns `{"status": "not_running"}` and publishes `game.state` with `idle`. `mirad` also publishes `idle` for every game at startup.

### `POST /v1/open-url`
Body `{"url": "scheme:..."}`. Opens a link whose scheme an app's launcher takes (Autodesk's `adskidmgr:` and `adsk.idmgr:`, which finish its sign-in) with the command the app's prefix registers for it, in the prefix of a running app of that launcher, else the one played last. Mira's `mira.open-url.desktop` entry, `mira open-url %u`, is what the desktop opens these links with. `{"status": "opened", "game_id"}`, `400 invalid_body`, `404 no_app_for_url` when no installed app takes the scheme, `404 no_url_handler` when its prefix registers nothing for it.

### `POST /v1/games/{id}/run`
Body `{"exe_path": "...", "args": "..."}`. Runs any executable in the game's prefix, provisioning the prefix first if there isn't one. This is how an installer is run by hand. It's opened as a `tool` launch option is: not a play session, but listed in the game's `tools` under its file name while anything it started runs; `{"status": "opened", "tracked": false}`, or `409 game_busy` while the game's files change. In a prefix it already had, once the program itself exits, the programs it installed (a new program folder, found as an install's is) that the game doesn't already start are published as `game.programs_found`. `409 program_missing` when `exe_path` (relative to the game's folder, or absolute) isn't a file; a Windows path such as `C:\...` isn't checked.

A native program without its executable bit is `409 not_executable`. A launch or run whose program still can't be started (its interpreter is missing, exec is refused) answers `409 exec_failed` rather than `200`.

### `POST /v1/games/{id}/install`
Body (optional) `{"interactive": bool, "installer": "path", "target": "library root"}`. Runs the installer of a game waiting on `install` in its prefix. `target`, one of `library_folders` (else `400 invalid_body`), makes a prefix not yet in Mira's prefix folders on that root's disk instead, since the game installs into its prefix: for an installer on a disc or a mounted image, which is full or read-only. Without `target`, a game whose folder is outside every library root uses the first one. Inno Setup, NSIS and MSI installers run silently with `install.inno_args`/`install.nsis_args`/`install.msi_args` and a free folder in the library as the target, passed as a `Z:` path: beside the installer when it's in a library root, else in `relocate.install_root` (or the first library root), so the installer's folder keeps only the installer and the game isn't counted as its prefix's. An MSI whose library path has spaces (msiexec splits `TARGETDIR=` at them) gets `C:\Games\<name>` in the game's prefix instead. A game that still ends up inside the prefix's `drive_c` (an installer shown with its window, or that ignored the target) is moved to that library folder afterwards, a link left at the old place for the paths the installer registered; if the move fails it stays where it is; anything else is shown. `installer` (absolute or relative to `install_path`) picks the file and also works for any other `not_set_up` game. One installer runs at a time, in a systemd scope of its own (as a game does), so one that runs the system out of memory is killed without mirad. Its command line, output and exit code (and an Inno Setup or MSI installer's own log, from `/LOG=` or `/l*v`) go to the game's log (`game:<id>`, which is `active` while it runs), replacing the last launch's, which is kept as `<id>.log.1`. Afterwards the game executable is looked for in that target, in `install_path` (only executables the installer wrote, not ones packed beside it, such as a repack's checksum tool) or in new program folders: under `install.detect_dirs`, the user's `AppData/Local` and `AppData/Roaming`, `ProgramData` or right in `C:\`, plus wherever a new uninstall entry in the prefix's registry says it installed (another drive, or a folder outside the prefix through `Z:`). The biggest new one is the game, after the installer's own child processes finish. A game found in a new folder moves there, to its own folder rather than a publisher's folder around it (`Program Files/Ubisoft/<game>`): `installer_dir` keeps the old one, a game still named after the installer (or with a generic name) is renamed from GOG's `goggame-*.info`, the uninstall entry the installer registered for that folder, the folder's name or the exe's product name, the first that isn't generic, and its prefix follows the new name, and its metadata is fetched again unless `metadata.fetch` is off. A job (kind `install`). Events: `game.install.started`/`finished`/`failed` and `game.updated`, also for an installer a scan runs on its own (a download from links). An MSI whose log shows it failed its .NET Framework check (wine-mono reports 4.7) gets its prefix remade on UMU-Proton 10.0-4 (downloaded if missing) with winetricks' `dotnet48`, and runs again, when the prefix was made by this install; otherwise it fails with `needs_dotnet`. Errors: `409 no_installer`, `409 install_running`, `404 installer_missing`.

### `GET /v1/games/{id}/installer[?path=]`
`{"path", "size_bytes", "estimated_install_bytes", "format": "inno"|"nsis"|"msi"|"unknown", "silent", "silent_args", "targets": [{"path", "free_bytes"}]}` for the game's installer, or for `path`. `estimated_install_bytes` is a guess at what the game takes once installed, from the storage line of Steam's system requirements in its metadata (the larger of minimum and recommended), -1 without one. `targets` lists the library roots to pass as the install's `target` when the game's folder is outside every one of them (a disc or a mounted image), the first being the default; empty otherwise.

### `DELETE /v1/games/{id}/installer`
Deletes the game's `installer_dir` and clears it, returning the game. Only inside a library root, and never when that folder also holds the game's `install_path` or `data_dir` (`409 installer_dir_in_use`). `404 no_installer_dir` when there's none, `409` while the game runs.

### `GET /v1/games/{id}/install/progress`
The install as the [shared record](#operations) with `kind` `install`: `state` is `idle` (none yet), `queued`, `running`, `finished` or `failed`. Silent installers report no percentage, so `done` (bytes written) is the progress signal. `total` is the installer's `estimated_install_bytes`, 0 without a guess; `done` can pass it, since the guess can be low. `message` is the error of a failed one. Kept in memory only.

### `POST /v1/games/{id}/detect`

Looks through the game's install folder again and replaces `candidates` with what's there now, so programs since removed drop out and new ones appear. The program stays when it's still found, else the best candidate is picked; either way `reviewed` goes back to false. 409 `not_installed` when the game has no install folder. Answers the game, as `game.updated`.

### `POST /v1/games/{id}/confirm`
Body `{"name"?, "exe_path"?, "installer"?, "app"?, "steam_appid"?}`, the user's answers for a `not_set_up` game; what's left out keeps what Mira picked. `exe_path` is relative to the game's folder or absolute; inside its prefix, the folder it's in becomes the game's. With `installer` true the game then waits on `install`, else it becomes `ready`, or `setting_up` while its prefix is made. `steam_appid` is the title it is on Steam, 0 for none. Returns the game and publishes `game.updated`. Errors: `409 already_set_up`, `409 install_running`, `409 game_running`, `409 no_executable`.

### `POST /v1/games/{id}/relocate`
Body (optional) `{"install_path"?, "data_dir"?}`. Moves the game's files and prefix to those paths, leaving one left out of the body where it is, or with no body into Mira's layout (`relocate.install_root`, which is the default Mira folder's Games unless set, or the first library root when that isn't a library root, and `prefix_root`, or the [prefixes folder](#library-folders) of the game's disk when that's another, named per `prefix_naming`). Targets must be inside a library root, `prefix_root` or another disk's prefixes folder. Store games keep their install folder unless one is given, since their store tool tracks it; Lutris games don't: once moved they become `manual` games (their `source_ref` is `lutris:<slug>`), which a later Lutris import leaves alone. When one folder is inside the other (a prefix holding the game), the outer one moves and the inner one follows. A game run from an AppImage moves as that file alone, into a folder of its own, whatever else its folder holds. Otherwise an install folder that holds another game or a library root isn't moved (`shared_folder`). A program the game only runs (an executable outside the game's folder, or an AppImage handed the game's file in `args`, like an emulator) stays where it is. Moves across filesystems copy then delete. A link inside a moved folder that pointed into it by an absolute path (a prefix's `drive_c/users/<name>` as Lutris makes it) points at the same place in the new folder afterwards; links elsewhere are left as they are. A [job](#jobs) whose result is the moved game; publishes `game.updated`.

### `POST /v1/games/relocation`
What moving each game into Mira's layout (`relocate` with no body) would do, to show before asking: `{"ids": [...]}` answers a list, in order and without unknown ids, of `{id, name, files, prefix}`, or `{id, name, error}` with the error envelope's fields when the move would be refused (`shared_folder`, `no_library_root`). `files` and `prefix` are each `{action, from, to, reason, copies}`: `action` is `move` (`from` goes to `to`; `copies` when that's another disk, so it's copied then removed), `follow` (it's inside the other one and moves with it), `stay` (`reason` says why, such as "Steam keeps track of them"), `in_place` (already there) or `none` (the game has no such folder). Nothing moves. Sizes come from `POST /v1/games/removal/sizes`, which measures the same folders.

### `GET /v1/games/{id}/tricks`
`{"installed": [...]}`: the verbs winetricks has installed in the game's prefix, in the order it ran them, from the `winetricks.log` it keeps there. Empty for a game without a prefix.

### `POST /v1/games/{id}/tricks`
Body `{"verb": "corefonts"}`. Runs `winetricks --unattended <verb>` in the game's prefix. Fails if the game has no provisioned Wine or Proton prefix or winetricks isn't available (see `/v1/runners/tools`). A job (kind `tricks`) that runs one at a time. Events: `tricks.started`/`finished`/`failed`.

## Library

### Library folders

The library folders are Games and Applications in each Mira folder plus `other_folders`, which is an ordinary setting. Changing either (through the API or a hand edit) also updates the watcher. A folder taken out marks the games found in it (`scan` and `manual` ones) `missing`, as if their drive were unplugged: a scan after it's added back restores them, and when the same folders turn up in another library folder (the drive mounted elsewhere) they're followed there with their history, their prefix too when it moved along under the same mount point.

Every prefix goes in `prefix_root` while `prefixes_in_one_folder` is on (the default), wherever the game is. With it off, a Windows game on another disk than `prefix_root` gets its prefix on its own disk: in the `prefixes` folder of the Mira folder on that disk (whether or not the library folder is inside it), or with none there, in a `prefix` folder inside the game's own folder, so each prefix lives, moves and is deleted with its game. Scans never look in a prefix for games.

### `POST /v1/stream/refresh`
Asks the computer in `stream.server` for its games in the background, unless that was done in the last minute, and answers `202 {"status": "refreshing"}`. A game it has that isn't in the library is added with source `stream`, and one it no longer has is removed; while it can't be reached, only `reachable` changes. Publishes `game.updated` and `games.removed`.

### `POST /v1/stream/quit`
Quits whatever Moonlight has running on the computer in `stream.server`, as a game a lost connection left there, and answers `{"status": "quit"}`. `502` when that fails.

### `POST /v1/library/scan`
Scans every library root now: adds new games (each folder in a root or in one of its [sorting folders](#folders-by-tag), and each AppImage loose in one), follows games whose folder was moved by hand within the library folders, marks vanished ones `missing` (or removes them with `library.remove_missing`, except in a root that is empty, like an unplugged drive's mount point; a root that can't be read marks nothing), restores ones that came back, and provisions games still waiting on a runner. Each change publishes its own event. A [job](#jobs) whose result is `{"added": 1, "missing": 0, "restored": 0, "moved": 0}`. The watcher runs the same scan on its own when a root changes, but only for new arrivals.

### `POST /v1/library/relocate`
Body (optional) `{"ids": [...]}`. Relocates those games, or every game without a body, into Mira's layout (inside the game's [sorting folder](#folders-by-tag) when the destination is sorted by tag), one at a time, publishing `game.updated` and `job.progress` as each one moves. A [job](#jobs) whose result is `{"moved": N, "failed": N, "errors": [{"id", "error": {...}}]}`.

### `POST /v1/library/import/classify`
Body `{"path": "/absolute/path"}`. Says what a dropped file or folder is, without moving it: `{"kind": "game" | "app" | "unknown", "name", "reason", "programs": [{"path", "platform", "installer"}], "installer"}`. An AppImage is read from its own desktop entry (its `Categories`); anything else is looked up on Steam's store by exact name (software or game). `programs` are what could start it, best first: for a folder its executables scored the way a scan scores them (`path` relative to it, up to 8), for a file the file itself. `installer` marks one named like an installer, or an `.msi`; the top-level `installer` is the first program's. 400 `invalid_body` for a missing or relative path, 404 `not_found` when it doesn't exist.

### `POST /v1/library/import`
Body `{"path": "/absolute/path", "kind": "game" | "app"}`. Moves the file or folder into the first games folder (`game`) or the Applications folder (`app`) among the library folders. A [job](#jobs) of kind `import_path` whose result is `{"path"}`, the new location (from another drive it is copied beside the root first, then the original is removed); the watcher then scans it. 400 `invalid_body` for a bad body or kind. The job fails with `source_missing`, `no_library_root` (no games or Applications folder among the library folders), `already_in_library` (the path is inside a library root already) or `target_exists`.

### Folders by tag
`tags.sorted_roots` lists the library folders whose games are sorted, and `tags.folders` the tags that get a folder in each of them: `{"tags": {"sorted_roots": ["~/Mira/Games"], "folders": ["RPG", "Strategy"]}}`. A library folder not listed is never touched; with no folder tags, a listed one sorts only hidden games. A game's place is `<root>/[.hidden/][<folder tag>/]<its folder>`: the folder tag is the game's own pick (`folder_tag`, below) while it has that tag and it's a folder tag, else the first tag in `tags.folders` (in that order) the game has, matched ignoring case and spelled as listed; `.hidden` holds games tagged `hidden`. So reordering `tags.folders` moves the games with several folder tags and no pick. `favorite`, `hidden` and `app` can't be folder tags, and a tag can't contain `/` or start with `.`.

- Only `scan` and `manual` games directly in that shape move; store installs, programs a game only runs, and folders put deeper by hand stay. A loose AppImage moves as its file.
- A game installed inside its prefix (under `prefix_root` or its own `data_dir`) never moves: it gets a link at its place instead, named after the game, in the Applications root for an `app` and the first other root for a game. The link moves with its tags, goes away when sorting is turned off or the game is removed, and is stored as `library_link`. Scans and the watcher never follow such a link or add one as a game; a link someone made to a game folder elsewhere is a game like any other.
- A tag change (either PATCH, or a [`/v1/tags`](#tags) call), a change to `tags.folders`, `tags.sorted_roots`, `other_folders` or `mira_folders` (by a request or a hand edit of `settings.toml`), a game's exit and mirad's start each sort what's out of place, as a `relocate` [job](#jobs), one at a time and each against the tags as they are when it runs, whose result is `{"moved": [...], "failed": [{"id", "error"}]}`; for one game its failure is the job's. Nothing starts when nothing has to move. Moves are renames only: a target that exists (`target_exists`) or is on another drive (`cross_device`) leaves the game where it is. A running game is sorted once it exits.
- The reverse holds too: a scan or the watcher follows a game whose folder (or link) was moved by hand within the library folders and changes its tags to the new place. A new game found in a sorting folder gets its tags the same way. A folder is matched to a game whose folder is gone by its executable inside, then by every executable the detector saw for it, then by the same folder name. When that still leaves several, the folder is an unclear move: it isn't added, those games aren't marked missing, and `library.move_unclear {folder, games: [{id, name}]}` is published until someone settles it (below). A game whose whole sorting folder was deleted is missing like any other. With `library.remove_missing` on, a game whose folder turned up in another library folder is only marked missing, so that folder's scan follows it with its history.
- A sorting folder a game leaves (moved, followed or deleted with its files) is removed once no game is inside and it holds nothing but file-manager leftovers (`.directory`, `.DS_Store`, `Thumbs.db`, `desktop.ini`). A scan alone never removes one, so an empty folder made to drag games into stays.
- A game's `folder_tag` is the folder tag picked for it over `tags.folders`' order, empty to follow that order. Set it with `PATCH /v1/games/{id}` or the batch `PATCH /v1/games` (`""` clears it). It's ignored while the game lacks that tag, and cleared when the tag comes off the game, so adding the tag back later follows the order again. `/v1/tags/rename` renames it. A folder moved by hand into a folder tag's folder sets it, unless the order already puts the game there.
- Each game record has `sort_root`, the library folder (as `library_folders` spells it) the game is sorted in, or `null` for one that never moves; `folder_tags`, that folder's folder tags in order, or `null` while it isn't sorted; and `folder`, the folder tag the game's folder is in, or `null`. A change to `tags.folders`, `tags.sorted_roots`, `other_folders` or `mira_folders` publishes one `library.changed`, so clients refetch every record, since any of them may now say something else.

### `GET /v1/library/unclear`
The unclear moves scans found: `{"moves": [{"folder", "games": [{"id", "name"}]}]}`.

### `POST /v1/library/unclear`
Body `{"folder": "...", "id"?: "..."}`. Settles an unclear move: with `id` (one of its games) the folder becomes that game's, with its tags following the new place; without, it's added as a new game. The library folders of the other games it could have been are scanned again before it returns, so each is marked missing or followed to where it went. Returns the game; publishes `library.move_settled {folder}`, which is also published when an unclear folder disappears on its own. `404 move_not_found` for a folder that isn't one.

### Mira folders and drops
`mira_folders` lists the Mira folders, `~/Mira` by default, one per disk; each holds the usual Games, Applications and other folders, and adding one is a PATCH of `mira_folders`, whose Games and Applications are then watched. With `library.auto_drives`, mirad does that by itself at startup for each internal drive it can write to with 20 GB free (not the boot drive, nothing removable or read-only), as `<drive>/Mira`; each drive is set up once, so one removed from the list stays removed. `default_mira_folder` is where downloads go unless told otherwise; empty means the Mira folder in the home folder. The folder settings that live in a Mira folder are empty by default and then mean their folder in the default Mira folder: `prefix_root` (prefixes), `relocate.install_root` (Games), the stores' `install_root` (Games/Epic, Games/GOG, Games/Itch, Games/Amazon), `humble.download_root` (Games/Humble) and `emulators.roms_root` (Roms). What went into another Mira folder while it was the default stays known: scans leave every Mira folder's store folders to their store, and an emulator's games are found in every Mira folder's Roms. The watcher watches the top of each Mira folder. Something new there (a file or folder other than the folders settings name or hold, Games and the rest, or a dot-name) is sorted once its size settles: an archive waits for the user (see [Archives](#archives)); a program, or a folder holding one, goes into that Mira folder's Games or Applications by the same guess as `/v1/library/import/classify`; anything else that one added emulator runs goes to it (moved). When the guess is unknown, or more than one emulator runs it, Mira publishes `library.drop_unclear {path, name, reason, choices: [{id, label}]}` (a choice's `id` is `game`, `app` or an emulator's id) and leaves it where it is. Anything else stays where it is. What's there when mirad starts is sorted the same way.

### Archives
An archive in a library or Mira folder is never extracted on its own. It waits here, in memory, until the user says what to do. While another app has it open, or is writing what it holds, `taken_by` names that app; once it's done its folder is found like any other and the archive isn't offered.

- `GET /v1/library/archives` returns `{"archives": [{path, name, bytes, volumes, root, taken_by}]}`.
- `POST /v1/library/archives/inspect` `{"path", "password"?}` lists one without extracting it: an archive's fields plus `password_needed` (no saved password, nor the one given, opens it), `suggested_name`, `programs: [{path, bytes, platform, installer}]` best first, `unpacked_bytes` and `free_bytes`.
- `POST /v1/library/archives/extract` `{"path", "password"?, "delete_archive"?` (true)`}` plus `confirm`'s fields: extracts it as an `extract_archive` job into a folder named after it, and sets up the game found in it with those answers. An archive holding only one folder (macOS's `__MACOSX` aside) gives that folder's contents, so `Celeste.zip` with `Celeste/` inside never becomes `Celeste/Celeste`; an `exe_path` from the listing inside it is taken as relative to it. A password that works is saved. `409 archive_busy` while another app extracts it. Both answer `409 archive_downloading` while a downloader is still writing it (an unfinished-download file beside it, or a missing volume).
- `POST /v1/library/archives/leave` `{"path"}` leaves it to another app.

### `GET /v1/library/drops`
`{"drops": [{path, name, reason, choices}]}`: the unclear drops waiting for an answer.

### `POST /v1/library/drops`
Body `{"path": "...", "choice": "..."}`. Moves an unclear drop where `choice` (one of its choices) says, as a [job](#jobs) of kind `sort_drop`, and publishes `library.drop_settled {path}`, which is also published when it disappears on its own. The job fails with `drop_not_found`, `invalid_choice`, or the error of the import or emulator add.

### `GET /v1/library/size?source=&ref=`
What installing a store title downloads and then takes on disk, asked of its store tool: `legendary info --json` for Epic, `gogdl info` (its all-languages size) for GOG, `nile install --info --json` for Amazon; for Steam, the public manifests of the depots Steam would install, read from its local app cache (`appcache/appinfo.vdf`: the Linux build when the game has one, else Windows, without shared redistributables, DLC or other languages). `{"download_bytes", "install_bytes"}`, -1 for one the store doesn't give. Kept while mirad runs (up to 500 titles), so asking again is free, and an install of that title reports its `total` from it. `400 invalid_param` without both, `400 size_unsupported` for another store, `404 size_unknown` when the tool's answer (or Steam's app cache) has no size, and the tool's own error (signed out, missing) otherwise.

### `GET /v1/library[?source=epic|steam|gog|itch|amazon|office|free][&fresh=1]`
What each account owns, whether or not it's installed:

```json
[{ "source": "epic", "ref": "e8bbb84be35640cda646233152ff3428", "title": "Brotato",
   "installed": true, "game_id": "epic-e8bbb84be35640cda646233152ff3428",
   "play_seconds": 0, "owned": true, "hidden": false }]
```

Titles come in each store's own order; Steam's is its library's (by each game's `sortas` name in the app cache where it has one, else its name, ignoring case), with or without a Web API key. `ref` is the store's id and what `/v1/library/install` takes. `installed` and `game_id` say whether Mira tracks it as `<source>-<ref>`. `hidden` is the game's `hidden` tag once installed, and before that whether the title was hidden with `POST /v1/library/hidden`. `play_seconds` comes from the store (only Steam reports it). `owned` is false for a paid itch game listed from a collection the account hasn't bought. `store_url` is the title's store page, for Steam, itch and GOG (the others don't give one). `host` is the site an itch.io title not yet installed comes from when itch.io doesn't host it (as the [install description](#itchio) names it), asked of butler with each check of the list. `protondb_tier`, `steam_tags` (most voted first) and `steam_reviews` (`{score_description, percent_positive, total_reviews}`, Steam's user reviews of the title or, with `metadata.steam_by_name`, of the Steam game of its name) are there when cached.

Each source's owned titles are stored in cache.db as it last listed them, so the listing answers at once; titles become games once installed. A source never listed yet is asked during the request. Every other one is re-checked in the background, one check per source at a time, between `library.catalog_checking` and `library.catalog_checked` (`changed` says whether the list differs, the cue to list again). `fresh=1` asks each source during the request instead. After each check that reached a store, its installed games are checked for updates in the background (itch.io, Epic and Amazon; see `store_update` on a game). Signing out of a store drops its stored list. A source that couldn't be asked (not set up, signed out, its store unreachable) is left out of the full listing; asked for alone with `source=` and never listed before, it answers `502` with its error instead of an empty list (`400 unknown_source` for a name that isn't one), and `GET /v1/<source>/status` tells more. Steam needs `steam.web_api_key` and `steam.steamid64` to list games that aren't installed. Humble Bundle isn't included.

### Free games
`free` is a store with no account: the games in `data/free-games.json`, downloaded from `free.manifest_url` once a day, with the copy built into Mira when it can't be. Each game has a `category`, shown in its `GET /v1/library` entry, and a `version`; an installed game whose `.mira-version` is older has `"update": true`, and `POST /v1/library/update` installs the new one over it, keeping files the game wrote itself. A game is pinned downloads (checked against their sha256), itch.io uploads (downloaded without an account, after checking the game is free and not on sale), system packages it needs (until they're installed the install fails with `missing_packages` and a `packages` fix for the feature `free:<ref>`), and what starts it: a file in its folder (with `"platform": "web"`, a page the browser runner serves like any HTML game), a command run from a `play.sh` it writes, or a page played online in the browser runner. Its `cover` is the art it gets, picked by hand since a lookup by name can find another game's.

### `POST /v1/library/hidden`
Body `{"source": "epic", "refs": ["..."], "hidden": true}`. Hides or shows owned titles. An installed title's game gets or loses the `hidden` tag (publishing `game.updated`); any other title is kept hidden in mira.db, so its game is tagged `hidden` when it's installed, and removing a hidden game keeps its title hidden. Answers and publishes `library.hidden_changed` with the body.

### `POST /v1/library/install`
Body `{"source": "...", "ref": "...", "library"?: "..."}`. Installs an owned title as a job (kind `install`, target `<source>-<ref>`). Answers 409 `already_installing` while one for that title runs.

- `epic`: `legendary install` into `epic.install_root`.
- `gog`: `gogdl download` into `gog.install_root/<id>`.
- `itch`: Mira picks the build (see [itch.io](#itchio)); one on itch.io goes through butler's install sequence, builds on other sites through Mira's own [downloads](#downloads).
- `amazon`: `nile install` into `amazon.install_root`.
- `steam`: with the account Steam is signed in as, without Steam's install dialog: Mira writes the game's `appmanifest_<appid>.acf` into the library in `library` (one of [`GET /v1/steam/libraries`](#get-v1steamlibraries); optional when there's only one) and restarts Steam, which then downloads it. The restart waits while one of Steam's windows has focus (Steam's dialog opens instead after 5 minutes of that). A Flatpak Steam that's running isn't restarted. If mirad stops while Steam is closed for the restart, it starts Steam again as it was when it next starts, and takes its manifest back. Steam starts again as it was just before: its options, its window shown, minimized or in the tray, Big Picture, the page it showed (from its built-in browser's history), the friends list, the window's place and desktop (X11), with focus given back. A Steam that wasn't running starts in the tray and is closed again once the downloads Mira follows are done, unless the user has opened its window, started a game or started Steam again themselves meanwhile. Steam's own dialog opens instead when that's unsure: the app cache doesn't list the game as owned, Steam already has a manifest or folder for it, several libraries and none picked, a game Steam started is running (the restart would end it), Steam is the session (gamescope, SteamOS), Steam wouldn't sign in again by itself (no saved sign-in, or offline mode), Steam doesn't close, or no download starts within 3 minutes; Mira's manifest is taken back then. Without the dialog, the job follows Steam's download (`library.install.progress`, from the manifest's `BytesStaged` and `BytesToStage`, and the download folder's size between Steam's writes) and finishes once Steam has installed the game; it fails with `steam_install_stopped` if the download is cancelled or the game uninstalled in Steam. Once Steam has been closed for a minute, or the download hasn't moved in 30 minutes (paused, offline, out of space), Mira leaves it to Steam: `library.install.handed` (`{"source", "ref"}`), then `library.install.finished`; the game shows up once Steam has installed it. Cancelling the job undoes the install: Steam is closed, what it downloaded and the manifest are removed, and it starts again as it was (Steam's uninstall prompt opens instead when restarting isn't safe). Through the dialog, the job finishes once the dialog opens. `not_enough_space` when the library has less free space than the game takes, `unknown_library` for a folder that isn't one of Steam's. The game appears once Steam has installed it (see [`POST /v1/steam/scan`](#post-v1steamscan)).
- `office`: the Office Deployment Tool adds the app to Microsoft 365's prefix.
- `free`: the free games list (below) downloads the game into `free.install_root/<ref>`.

A missing tool or login fails the install with `library.install.failed`, whose `code`, `hint` and `fix` say what's needed. Afterwards the title is imported and provisioned. Events: `library.install.started`/`finished`/`failed` and `library.install.progress` (`progress` 0..1, `eta` seconds, `bps`, `downloaded` and `total` bytes of the download, `total` from the tool's own count or else [the size](#get-v1librarysizesourceref) asked before; -1 when not reported) for Epic, GOG, Amazon, itch and Steam (without its dialog).

Installing a title again while it's paused resumes it: the store tool continues from the files it left.

An install or update is noted until it finishes, fails or is cancelled. One cut short by mirad stopping or crashing is taken up again at its next start, as a new job with its own `library.install.started`. Steam goes on with its own.

### `POST /v1/library/install/pause`
Same body. Stops a running Epic, GOG or Amazon install or update and keeps its files: legendary, gogdl and nile get SIGTERM, then SIGKILL after 3s. Answers `{"status": "pausing", "job": "<id>"}`; the job ends as `cancelled` and `library.install.paused {source, ref, update}` follows. Other stores return `409 pause_unsupported`, and a title with no install running `409 not_running`.

### `GET /v1/library/install/paused`
The paused installs, `[{"source", "ref", "update"}]`. Kept over a restart. It also lists installs a mirad's end cut short that need the user: Microsoft 365's, one that failed when it was taken up again, and one that was under way at three starts in a row.

### `DELETE /v1/library/install/paused?source=&ref=`
Forgets a paused install, publishing `library.install.failed` with code `cancelled`. Its files stay, as with a cancelled install. `404 not_paused` if it isn't paused.

### `POST /v1/library/update`
Same body and events as install. For Steam the job fails with `unsupported` (`library.install.failed`). The game's saves are backed up first (reason `before_update`), since an update writes over the game's folder, where some games keep them; a game with no saves found updates all the same.

### `GET /v1/library/artwork?source=&ref=`
A not-installed title's cached cover, or `404 artwork_not_found`. It is cached under `<source>-<ref>`, so the game keeps its cover once installed.

### `GET /v1/library/metadata?source=&ref=`
A not-installed title's cached details, shaped like `GET /v1/games/{id}/metadata`, or `404 metadata_not_found`.

### `POST /v1/library/artwork`
Body `{"source": "epic", "titles": [{"ref": "...", "title": "..."}]}`. Queues a fetch for each title missing its cover, or its details (with `metadata.title_details` on) or whose details are older than `metadata.refresh_days`, and not already queued. A title gets a cover within 450x675 and its store info, reviews and ProtonDB tier. Steam titles are fetched 50 to a store request. Returns `202 {"queued": n}`, or `200 {"queued": 0}` when `metadata.fetch` is off. Covers come from the store where possible (Steam's store API, Legendary's and nile's cached art, GOG Galaxy's games database for GOG, itch and Amazon), otherwise from SteamGridDB. Events: `library.artwork_ready`/`artwork_failed`.

## Tags

Tags are a game's `tags`; `favorite`, `hidden` and `app` have their own actions, so these endpoints refuse them and leave them out of their lists. Tags match ignoring case. Tags Mira makes (a Lutris category) are in Title Case as Steam names its tags: each lowercase word capitalised except short joining words ("Free to Play"), other casing kept ("RPG"). Every write keeps one spelling per tag, whoever sets it: `favorite`, `hidden` and `app` in lowercase whatever case they were typed in (so a game tagged `Hidden` is hidden), any other as the library already spells it, else in Title Case; a game's copies of a tag in other cases merge. A library from before this was brought to one spelling once, each tag as most games spelled it. With `tags.steam` on, a game's or store title's [metadata](#metadata) fetch also stores its Steam tags (the 20 Steam shows, most voted first) in its metadata record as `steam_tags`, from the same Steam store request as its details: a Steam game's by its appid, any other game's (with `metadata.steam_by_name`) by a Steam game of exactly its name. A store's launcher (`source` `launcher`) gets none. Clients offer them as tags, and with `tags.steam_new_games` a game just added (scanned, imported, installed or added by hand) gets, once its first fetch is in, each of its Steam tags that is already one of the library's tags or in `tags.folders`, spelled as the library has it (`game.updated` follows). Other Steam tags are never added to a game.

### `GET /v1/tags`
`{"tags": [{"name", "count", "ids", "folder", "steam_ids"}], "steam": [{"name", "count", "ids"}], "steam_missing": N}`. `tags` are the library's, most games first, spelled as first seen, with the games that have each, whether it's in `tags.folders` (a folder tag no game has yet is listed with none), and the games Steam gives it. `steam` is every Steam tag on the library's games that isn't one of `tags`, most games first. `steam_missing` counts the games with a metadata record but no Steam tags in it yet (fetched before `tags.steam`, or Steam didn't answer).

### `POST /v1/tags/fetch`
A [job](#jobs) (kind `tags`) that fetches the Steam tags of the games `steam_missing` counts, batched; result `{"fetched": N}`. A game with no Steam match is stored with none, so it isn't asked again.

### `POST /v1/tags/set`
Body `{"name": "...", "ids"?: [...], "folder"?: bool}`. Afterwards exactly the games in `ids` have the tag: it's added at the end where missing and taken off every other game. `folder` also adds it to `tags.folders` or takes it out (publishing `config.changed`); sent without `ids`, that's all it changes. Returns `{"games": [...]}` with the games that changed, publishes `games.updated`, and sorts their folders.

### `POST /v1/tags/rename`
Body `{"from": "...", "to": "..."}`. Every spelling of `from` becomes `to` in place on every game (a game that already had `to` keeps one), and in `tags.folders`, so its folder is renamed too. Returns and publishes like `set`.

### `POST /v1/tags/remove`
Body `{"name": "..."}`. Takes the tag off every game and out of `tags.folders`. Returns and publishes like `set`.

### `POST /v1/tags/preview`
Body `{"folders"?: [...], "sorted_roots"?: [...], "tags"?: {"<id>": [...]}}`: `tags.folders` and `tags.sorted_roots` as they would be, and games' tags as a client is editing them, none of it saved. Returns `{"moving": [{"id", "name", "to"}]}`: the games (and links) that would move, and where to, so a client can say what a change does before asking for it. Folder tags the setting would refuse are `400 invalid_setting`.

## Hidden games

Hidden games are those tagged `hidden`, plus store titles hidden with `POST /v1/library/hidden`. With a password set they start locked each time mirad starts, and while locked mirad answers as if they weren't there:

- **Lists leave them out.** Every list skips them, whatever is asked for: `GET /v1/games` (even with `include_hidden` or `tag=hidden`), `/v1/tags` (their ids and counts), `/v1/library`, `/v1/sources` counts, `/v1/steam/installed`, `/v1/library/unclear`, `/v1/library/install/paused`, `/v1/removed-games` and `/v1/tags/preview`.
- **Naming one is a missing game.** A request that names one answers `404 game_not_found`, as for a game that doesn't exist. That covers `/v1/games/{id}...`, `source` with `ref` in the query, and `id`, `ids`, or `source` with `ref`, `refs` or `titles` in the body. Their jobs answer `404 job_not_found`.
- **`POST /v1/tags/set` leaves their tags alone.**
- **Events about them are dropped.** A game hidden while locked is published as `game.removed` (or `games.removed`). Buffered events about them become `concealed` events with no payload when hidden games lock, so a reconnecting client isn't replayed them.

Only a crypt(3) hash of the password is kept (yescrypt from the system's libcrypt, in mira.db). With `hidden.lock_after_minutes`, they lock again once no client has reported activity for that long, unless a game is running. Every change of state publishes `hidden.changed` with `{password, locked}`, the cue for a client to fetch its games again.

### `GET /v1/hidden`
`{"password": bool, "locked": bool}`.

### `PUT /v1/hidden/password`
Body `{"current"?: "...", "password": "..."}`. Sets the password, changes it, or with `""` removes it. Once one is set, `current` must match it (`403 wrong_password`, after a pause). Leaves hidden games unlocked. Answers like `GET`.

### `POST /v1/hidden/unlock`
Body `{"password": "..."}`. `403 wrong_password` after a pause, or answers like `GET`.

### `POST /v1/hidden/lock`
Locks hidden games now. Answers like `GET`.

### `POST /v1/hidden/left`
A client left hidden mode: locks hidden games when `hidden.lock_on_leave` is on. Answers like `GET`.

### `POST /v1/hidden/activity`
Someone is using a client: restarts `hidden.lock_after_minutes`' count. `204`.

## Runners

### `GET /v1/runners`
Every installed build, discovered on each call. Proton builds come first, then Wine's, each best first in the order `auto` prefers (a distro-packaged build, then the preferred download source, then the newest), so the first of a kind is what `auto` picks for a game with no better fit:

```json
[{ "kind": "proton", "name": "GE-Proton11-7", "label": "GE-Proton11-7",
   "path": "/home/x/.steam/steam/compatibilitytools.d/GE-Proton11-7-x86_64",
   "version": "1789520217", "release": "GE-Proton11-7", "reference": "proton:GE-Proton11-7",
   "source": "proton_ge", "removable": true }]
```

`reference` is what `runner_ref` and `default_runner.*` use. `release` is the name the build's own files give. A Proton build is named by it, except one its owner replaces in place (a distro package under `/usr` or `/opt`, Steam's own Proton in `steamapps/common`), which is named by its folder (`proton-cachyos-slr`) so references survive its updates. `label` is a readable name, such as "Wine 11.18 staging-tkg". `source` is the download source the build matches, or empty. `removable` is false for builds outside `runner_search_paths`/`wine_search_paths`, such as distro, Steam or system builds.

Discovery also looks where Steam, the distro, Heroic, Bottles and Lutris keep builds, plus `/opt/*`, unless `runner_scan_common_dirs` is off. Proton builds only appear when `umu-run` is available. A build reachable through several paths is listed once. `native` and `steam` have no builds and never appear.

### `GET /v1/runners/sources?kind=proton|wine`
Download sources, preferred first: `[{"id": "proton_ge", "kind": "proton", "label": "GE-Proton"}]`.

- Proton: `proton_ge`, `proton_cachyos`, `proton_umu`, `proton_em`, `proton_sarek`.
- Wine: `wine_staging_tkg`, `wine_staging`, `wine_vanilla` (Kron4ek), `wine_ge`, `wine_lutris`.

GE-Proton reads its repo and asset pattern from `runner_sources.proton_ge.*`, and Kron4ek's staging-tkg, the default Wine download, from `runner_sources.wine.*`. Kron4ek's wine-proton builds aren't listed as plain Wine.

### `GET /v1/runners/catalog?kind=&source=`
Every release from one source (the kind's first by default, UMU-Proton for Proton), up to the newest 500, newest first, cached for 10 minutes to stay under GitHub's rate limit, and when GitHub won't answer the last list seen is sent instead of an error:

```json
[{ "tag": "GE-Proton11-7", "name": "GE-Proton11-7", "label": "GE-Proton11-7", "source": "proton_ge",
   "asset_name": "GE-Proton11-7.tar.gz", "size_bytes": 563784602,
   "published_at": "2026-09-16T02:28:16Z", "has_checksum": true, "installed": true }]
```

`name` identifies the release in events: the tag for Proton, the archive name for Wine.

### `POST /v1/runners/download`
Body `{"kind", "tag", "source"?}`. Without `source`, the source whose builds `tag` is named like (`GE-Proton10-1` is GE-Proton's), else the kind's first. Downloads a release into the first search path of its kind, checking its `.sha512sum`, `.sha256sum` or `sha256sums.txt` when there is one; a mismatch discards the download. A job (kind `runner`). Events: `runners.download.started`/`finished`/`failed` with `{kind, tag, name, label, source}`, and `runners.download.progress` with those plus `progress` (0 to 1) as each percent arrives, when the release's size is known. When a download finishes, games a missing runner kept from being set up are provisioned again.

### `GET /v1/runners/updates`
Removable builds whose source has a newer release that has gone 72 hours without a newer one, so a broken build its source soon replaces isn't offered. `GET /v1/runners/catalog` still lists every release.

```json
[{ "reference": "wine:wine-11.17-staging-tkg-amd64", "source": "wine_staging_tkg",
   "tag": "11.18", "name": "wine-11.18-staging-tkg-amd64", "label": "Wine 11.18 staging-tkg" }]
```

### `POST /v1/runners/update`
Body `{"reference": "kind:name", "games"?: ["id"]}`. Installs the newer release like a download, then moves what follows the old build onto the new one: every runner setting naming it (`default_runner.windows`, a store's `<id>.runner`, ...) and the games whose build Mira picked for them (their `picked` is `auto` in `GET /v1/runners/{reference}/games`). A game whose build the user picked stays on the old one unless its id is in `games`; their overrides naming the build move with them. The old build stays. The moved games arrive as `games.updated`, then `runners.updated {kind, from, to, games}` fires before `runners.download.finished`, which then carries `replaced`. `409 no_update` when nothing newer has been out 72 hours.

### `GET /v1/runners/{reference}/games`
The games set to that build: `[{"id", "name", "picked"}]`, `picked` being `auto` when Mira chose the build for the game (it follows the build's updates) or `user` when the user did (it stays on the build through an update unless asked).

### `GET /v1/runners/tools`

```json
[{ "id": "umu", "label": "umu-launcher", "installed": true, "path": "/usr/bin/umu-run", "doc": "..." },
 { "id": "winetricks", "label": "winetricks", "installed": false, "path": "", "doc": "..." }]
```

A copy on `PATH` wins over Mira's own in `~/.config/mira/tools`.

### `POST /v1/runners/tools/{umu|winetricks|rclone|whisper}/setup`
A job (kind `setup`) that installs the latest umu-launcher zipapp (needs python3) or winetricks script, rclone (for [cloud saves](#saves)), or whisper.cpp's server (for [voice typing](#voice-typing)) into `~/.config/mira/tools`. Only a client asking installs any of them. Events: `umu.setup.*`, `winetricks.setup.*`, `rclone.setup.*` or `whisper.setup.*`. For whisper the job also downloads the `voice.local_model` model when it isn't there, and reports its progress; asked again once it's installed, it updates whisper.cpp to its newest build.

### `DELETE /v1/runners/{kind}:{name}`
Removes a build that lives inside a search path. `400` for system builds, `auto`/`latest`, or kinds without builds; `404` if the build isn't installed. Publishes `runners.removed`.

### `GET /v1/runners/{kind}/schema`
What `runner_config` accepts for a kind: `[{"key": "gameid", "label": "umu game ID", "type": "string", "doc": "..."}]`, `label` in sentence case. Empty for every kind but `proton`. `404` for an unknown kind.

## Steam

Steam games are ordinary games with `runner_ref` `steam:<appid>`.

### `POST /v1/steam/scan`
Reads Steam's `libraryfolders.vdf`, `appmanifest_*.acf` and `compatdata/<id>/config_info` directly and adds or updates installed games; one Steam is still downloading (its `StateFlags` without the fully installed bit, 4) isn't added yet. A [job](#jobs) whose result is `{"added": 2, "updated": 0}`, counting only games that changed. A game is `windows` when it has a Proton prefix in `compatdata`, Steam's settings pick a Proton for it, or Steam's app cache lists no Linux build for it (`oslist`), else `native`. A rescan updates `name`, `install_path` and `data_dir` and leaves user settings alone, `platform` included, except that a game marked `native` with no Linux build becomes `windows`. mirad also runs this scan by itself, as an `import` job, once Steam has stopped writing the `appmanifest_*.acf` files in its libraries for 3 seconds, so a game installed or uninstalled in Steam (or through `POST /v1/library/install`) shows up without a scan. `exe_path` is never filled in, because Steam keeps the launch command in its `appinfo` cache; only `steam.launch_mode: "direct"` needs it.

### `GET /v1/steam/accounts`
Whether Steam is installed, and the accounts that have signed in to it on this computer, from `config/loginusers.vdf`: `{"installed", "found", "accounts": [{"steamid64", "account_name", "persona_name", "most_recent"}], "selected", "key"}`. `key` says whether `steam.web_api_key` is saved, which lists the games owned but not installed. The one Steam flags as most recent comes first, then the newest sign-ins. `selected` is `steam.steamid64`, or the first account while that's empty, which is the account owned games and playtime are read for. Without Steam, `found` is false, `accounts` is empty and `selected` is the `steam.steamid64` setting. `installed` says whether Steam's program is there, so it's also true for a Steam installed but never started, which has no folder yet, and false for a folder a removed Steam left behind.

### `POST /v1/steam/key/find`
Body `{"text"}`: text the user copied, such as Steam's Web API key page. Answers `{"key": "<32 hex digits>"}` for the key standing alone in it, or `{"key": null}`, so a client can save the key once it's copied, as stores' `login/find` does for a sign-in.

### `GET /v1/steam/libraries`
The Steam libraries a game can be installed to, Steam's own first, leaving out one on a drive that isn't there: `[{"path", "free_bytes"}]` (`free_bytes` -1 when unknown).

### `GET /v1/steam/installed`
The games Steam has installed here, read the same way as `POST /v1/steam/scan` but without adding them: `{"found", "games": [{"appid", "name", "last_played_at"}]}`, the most recently played first (from the `selected` account's `localconfig.vdf`). `last_played_at` is left out for a game never played, and for one not started since Steam installed it: Steam stamps `LastPlayed` as it installs, so with the manifest's own `LastPlayed` still 0, a date less than a day before the install finished (`LastUpdated`) isn't a play. Without Steam, `found` is false and `games` is empty.

### `POST /v1/steam/open`
Starts Steam, or brings its window up. Answers `{"status": "opened"}`.

### `POST /v1/steam/bigpicture`
Opens Steam's Big Picture through `steam steam://open/bigpicture`, starting Steam if needed. Answers `{"status": "opened"}`.

### `POST /v1/steam/status`
Body `{"status": "online" | "invisible"}`. Sets the Steam friends status through `steam steam://friends/status/<status>` and answers `{"status": "invisible"}`. Steam can't report the status back, so there is no GET. Answers 409 `steam_not_running` while Steam isn't running (by `~/.steam/steam.pid`), since the URL would start the client just to set a status, and 400 `invalid_status` for any other value.

## Lutris

### `GET /v1/lutris`
Whether Lutris is on this computer: `{"found", "data_dir"}`, found by its `pga.db` (`lutris.data_dir`, else `$XDG_DATA_HOME/lutris`). `data_dir` is empty when not found.

### `POST /v1/lutris/import`
Reads Lutris's `pga.db` (through the `sqlite3` CLI) and each game's YAML config (`lutris.data_dir` overrides where to look) and imports `wine` and `linux` runner games. A [job](#jobs) whose result is:

```json
{ "added": 3, "updated": 1, "other_runner": 2, "incomplete": 0 }
```

- `linux` games import as native with no prefix.
- `other_runner` counts games using other runners, which are skipped. Steam and Flatpak games are covered by the Steam scan and desktop entry import.
- `incomplete` counts Wine games with no `prefix` in their config and Linux games with a relative `exe`.

Nothing on disk is moved. `install_path` is the executable's folder and `data_dir` is the configured prefix. `runner_ref` is left empty so `default_runner.windows` applies, since Lutris's Wine version is often an alias. Lutris categories become tags in Title Case (`.hidden` becomes `hidden`, `favorites` becomes `favorite`) and are merged with existing tags, ignoring case. Re-importing updates Lutris's fields and leaves overrides alone. Lutris sets `install_path`, `exe_path` and `data_dir` on the first import; after that Mira's stay (a different executable picked in Mira survives) unless what they point at is gone. `candidates` lists the executables in the game's folder, unless the folder holds other games too. Lutris's `playtime` and `lastplayed` fill `play_seconds` and `last_played_at` until Mira has recorded a session of its own (`last_session_at`); after that Mira's record stays.

## Heroic

### `GET /v1/heroic`
Whether Heroic Games Launcher is on this computer: `{"found", "config_dir"}`, its config folder (`heroic.config_dir`, else `$XDG_CONFIG_HOME/heroic`, else the Flatpak's `~/.var/app/com.heroicgameslauncher.hgl/config/heroic`). `config_dir` is empty when not found.

### `POST /v1/heroic/import`
Imports the games Heroic installed, from its own files: Epic games from `legendaryConfig/legendary/installed.json`, GOG games from `gog_store/installed.json` (the program from the game's `goggame-<id>.info`, `start.sh` on Linux), Amazon games from `nile_config/nile/installed.json` (the program from the game's `fuel.json`) and sideloaded games from `sideload_apps/library.json`. A [job](#jobs) whose result is:

```json
{ "added": 3, "updated": 1, "unsupported": 1, "incomplete": 0 }
```

- `unsupported` counts macOS and browser games, which are skipped.
- `incomplete` counts games whose program, or a Windows game's prefix (`GamesConfig/<id>.json`'s `winePrefix`, its `pfx` folder for a Proton prefix), Heroic's files don't name.

The games' `source` is `heroic` and `source_ref` is `<store>:<id>` (`epic`, `gog`, `amazon` or `sideload`). They run through Mira's runners in Heroic's prefix, without the store's sign-in, as Lutris's do; `runner_ref` is left empty so `default_runner.windows` applies. A game Mira already has at that folder from its own Epic, GOG or Amazon source stays that source's. Nothing on disk is moved, and as with Lutris, Heroic sets `install_path`, `exe_path`, `args` and `data_dir` on the first import, after which Mira's stay unless what they point at is gone.

## Stores

Epic, GOG, itch, Amazon and Humble each wrap a command-line tool, and all five share one set of calls under `/v1/stores/{id}`, where `id` is `epic`, `gog`, `itch`, `amazon` or `humble` (`404 store_not_found` otherwise). Store games always launch through Mira's own runners, never through the store tool.

- `GET /v1/stores`: `[{"id", "name", "tool", "can_import", "can_logout"}]`.
- `GET /v1/stores/{id}/status`: `{id, name, installed, signed_in, account, tool}`. `installed` is whether the tool is, `account` is only known for Epic. `tool` is `{"source", "path", "version"}`, where `source` is `override` (the `<store>.*_bin` setting), `managed` (Mira's copy in `~/.config/mira/tools`), `path` or `none`, in that order. `version` is the release tag Mira downloaded for a `managed` copy, else what the tool prints for `--version`. A missing tool is not an error. GOG's and Epic's also have `helper`, the same shape plus `name` (`"comet"`, `"the EOS overlay"`); the overlay's `version` is Epic's (`1.3.7`).
- `POST /v1/stores/{id}/setup`: a [job](#jobs) (kind `setup`) that downloads the tool's latest release. Run it again to update. Result `{tag}`. Setups of one store run one at a time; one asked for while another runs stops once that has installed the tool. GOG's (labelled "Setting up gogdl and comet") also downloads comet's latest release (picked for this machine's processor by `runner_sources.comet.asset_pattern`); a failure there is only written to the setup log, since GOG works without it. Epic's ("Setting up legendary and the EOS overlay") also runs `legendary eos-overlay install` into `~/.config/mira/tools/eos-overlay`, which updates it when Epic has a newer one, and fails the same quiet way. With `epic.eos_overlay` on and Epic signed in, mirad also downloads a missing overlay itself at startup, as a `setup` job for `epic` labelled "Downloading the EOS overlay", so an account set up before Mira fetched it gets it without a click.
- `POST /v1/stores/{id}/login/begin`: `{url}`, the page to sign in at. Amazon makes a fresh one each time.
- `POST /v1/stores/{id}/login`: body `{"credential": "..."}`. Returns the status. What the credential is depends on the store:
  - Epic: the `authorizationCode`, or the whole page the login ends on (the JSON, or Firefox's JSON viewer copied as text). Legendary exits 0 on a bad code, so the result is checked through status; a rejected code fails with `400 login_failed`.
  - GOG: the `code` from the redirect URL, or the whole URL. An expired token is refreshed once.
  - itch: an API key from [itch.io/user/settings/api-keys](https://itch.io/user/settings/api-keys), checked with butler straight away.
  - Amazon: the amazon.com URL the login ends on, or its `openid.oa2.authorization_code`, after `login/begin`.
  - Humble: the `_simpleauth_sess` cookie from a logged-in browser.
- `POST /v1/stores/{id}/login/find`: body `{"text": "..."}`, text the user copied. Answers `{"credential": "..."}` when it holds what `login` takes, else `{"credential": null}`, so a client can sign in as soon as the right thing is on the clipboard. Stricter than `login`: a bare GOG or Amazon code isn't recognised (only the URL), an itch key or Humble cookie only when the text is nothing but that.
- `POST /v1/stores/{id}/logout`: forgets the sign-in. `400 logout_unsupported` for Humble, whose tool keeps its own session.
- `POST /v1/stores/{id}/import`: a [job](#jobs) (kind `import`) that adds the games the store's tool reports as installed, with the store as their `source`, and provisions a prefix for each. Result `{added, updated}`. `400 import_unsupported` for Humble.

### Epic

Wraps [Legendary](https://github.com/legendary-gl/legendary), whose Linux release since 0.21 is a zipapp that needs `python3` 3.10 or newer. Deleting an Epic game's files runs `legendary uninstall`.

### GOG

Wraps [gogdl](https://github.com/Heroic-Games-Launcher/heroic-gogdl), which needs `python3`. gogdl can't list owned or installed games, so the library listing uses GOG's own API with gogdl's token, and import only looks under `gog.install_root` (Games/GOG in each Mira folder unless set). The listing leaves out packs, DLC and other entries that aren't installable games; a game's owned DLC installs with it (`--with-dlcs`) while `gog.install_dlc` is on, and an update adds DLC bought since.

### itch.io

Wraps [butler](https://itch.io/docs/butler/). `mirad` starts `butler daemon` on first use and keeps the connection, so changing `itch.butler_bin` needs a restart.

- `GET /v1/stores/{id}/search?q=<words>`: games on the store matching the words, owned or not, for `steam`, `gog` and `itch` (itch through butler, so signed in). `free=1` keeps the ones that cost nothing (on Steam, also ones not yet priced). `{"items": [{"id", "title", "store_url", "free", "discount", "image_url"?, "in_library"?, "price"?, "full_price"?}]}`: `id` is the store's own (Steam appid, GOG product id, itch game id), `price` the store's own text in its currency (Steam's by the locale's country), `in_library` whether Mira tracks `<store>-<id>` (not on Epic offers or itch sales). A free itch game installs through `POST /v1/library/install` like a collection's; others are bought or added on `store_url`. Answers are kept 10 minutes. `404 not_searchable` for other stores, `502 store_unavailable` when the store doesn't answer as expected.
- `GET /v1/stores/{id}/free-now`: paid games free to keep right now, in the same shape: Epic's giveaways (`claim_url` is their checkout), and 100%-off sales on `steam`, `gog` and `itch`, with `full_price` and `ends` when the store says. An itch sale's `id` is its page, as the feed gives no game id. Claiming happens on the store's site. `404 no_free_list` for other stores.
- `GET /v1/stores/itch/collections`: the collections whose games `GET /v1/library?source=itch` lists: the account's own, then any added by link. `[{"id", "title", "games_count", "own", "url"}]`.
- `POST /v1/stores/itch/collections`: body `{"link": "https://itch.io/c/8213205/..."}`, or a bare id. The collection is read through butler first, so bad or private links are refused. Returns the collection with `201`.
- `DELETE /v1/stores/itch/collections/{id}`: removes a collection added by link.
- `GET /v1/stores/itch/games/{id}/install`: where installing the game would get it from, without installing: `{"from": "itch" | "elsewhere" | "none", "builds": [{"name", "site"}]}`. `builds` is the build butler would download, or with `elsewhere` every mirror of the build on other sites, in the page's order; `site` is `itch.io` or the other site's name ("Pixeldrain", "MediaFire", "MEGA"; else its host). A build behind a URL shortener or lengthener is named for the site it leads to, which takes its link from itch.io; `""` when that can't be found out. The catalog's `host` is named the same way.

Installing picks the build itself rather than leaving it to butler: a Linux build, then a Windows one, then an HTML game, the full game before a demo, and never one whose name says it's a patch, update, translation, walkthrough, guide, mod, soundtrack, wallpaper or artbook. One hosted on itch.io always wins. Many games, often the big ones, keep their builds on MediaFire, MEGA, Pixeldrain and the like, which butler refuses to download; when itch.io hosts no build, the external builds of the system's kind are mirrors of one game: Mira asks itch.io for each one's address (with the account's key, and its purchase of a paid game) and hands them to the [download queue](#get-v1downloads) as a store install, the sites Mira reads itself first. The game goes into its own folder in `itch.install_root` (named per `install.folder_naming`), keeps the id `itch-<id>`, and is imported and provisioned as butler's installs are; an import keeps it, though butler doesn't list it. Mira keeps which builds it came from and the file it got, for update checks. `itch_no_build` when itch.io has no Linux or Windows build; a download that fails for every mirror fails with `mirrors_failed`, naming the sites, with a `link` fix to the game's itch.io page.

Installed itch.io games are checked for updates whenever [`GET /v1/library`](#get-v1librarysourceepicsteamgogitchamazonofficefresh1) re-checks itch.io's list (in the background, after the list is answered) and after each import (`POST /v1/stores/itch/import`), with no timer of their own; each game's `store_update` is set and `game.updated` published when it changes. A game butler installed is asked of butler; one Mira downloaded from another site is compared with the builds it came from: a newer build there is an update when the file behind its link differs from the one Mira got (by name and size), or, where Mira can't read the site, when its name changed. Updating such a game downloads the new build over its folder, as unpacking it by hand would: files the new version has replace the old ones, and files only the old one had stay. A game butler installed updates through butler, over its own copy.

### Amazon Games

Wraps [nile](https://github.com/imLinguin/nile). Installed games (`amazon-<product id>`) run their `fuel.json` command through Mira's runner with the Amazon SDK variables `nile launch` would set.

### Humble Bundle

Wraps [humble-cli](https://github.com/smbl64/humble-cli). Humble has no installs, only downloads, so it isn't a library source. humble-cli has no JSON output, so its table output is parsed.

- `GET /v1/stores/humble/bundles`: `[{"key", "name", "claimed"}]`.
- `POST /v1/stores/humble/download`: body `{"bundle_key", "item_numbers"?}` (humble-cli's `1,3,5-7` syntax). A [job](#jobs) (kind `download`, target the bundle key) that downloads into `<humble.download_root>/<bundle_key>/`. Result `{bundle_key, path}`. A bundle with nothing to download, such as a Steam key, fails with `nothing_to_download`. Add the result with `POST /v1/games/manual`. A scan adds a folder there holding only audio, images, PDFs, EPUBs or comic archives (a soundtrack, an ebook) as a `ready` game with `"platform": "folder"`: it has no program or `data_dir`, and `POST /v1/games/{id}/launch` opens its folder with `xdg-open` and answers `{"status": "opened", "tracked": false}`.

## Store launchers

Battle.net, Ubisoft Connect and the EA app have no Linux client, so each is installed into its own prefix (game `launcher-<id>`). Games installed through a launcher are imported as `<id>-<ref>` with source `battlenet`, `ubisoft` or `ea`, sharing its prefix and runner. Microsoft 365 (`office`) works the same way: its install sets up the prefix with the [mira-winapp-shims](https://github.com/Mira-Launcher/Mira-winapp-shims) DLLs and Microsoft's Edge WebView2 runtime. Its apps (Word, Excel, PowerPoint, Outlook, OneNote, Access, Publisher) are then a library source like a store: `GET /v1/library?source=office` lists them and `POST /v1/library/install` installs one through the Office Deployment Tool, for the edition in `launchers.office.plan`, as `office-<app>`, tagged `app`. Deleting an app's files runs the Office Deployment Tool without it. Office signs in and checks the subscription itself; Mira never sees the account. Adobe Creative Cloud (`adobe`) installs into a prefix on [AdobeWine](https://github.com/le-birnes/AdobeWine), Wine with fixes for Creative Cloud and its apps: unless `launchers.runner` names a runner, the install downloads its newest release, or the fork or release `launchers.adobe.adobewine_url` links to, into Mira's `tools/adobewine` folder, where it is also a Wine runner. Creative Cloud's own entry is tagged `app` too. Creative Cloud's installer is shown and you sign in there; apps it installs into `Program Files/Adobe` (Photoshop, Illustrator, Premiere Pro, After Effects, InDesign, Audition, Media Encoder, Lightroom, Lightroom Classic, Animate, Bridge, Acrobat) import as `adobe-<app>`, tagged `app`, each launched by its own exe. `launchers.auto_import` imports on every scan. umu's `STORE` is set, and `GAMEID` comes from the umu database, so protonfixes apply.

### `GET /v1/launchers`
`[{id, name, kind, app, installer, game_id, installed, install_state, interactive_install, packages, prefix, runner_ref, error}]`. `kind` is `games` for a game launcher, or `apps` for one that brings applications (Microsoft 365, Creative Cloud, the Apps source). `app` is true for an app of its own (Fusion, AutoCAD, Inventor, 3ds Max, Revit, QuickBooks Desktop), whose entry is tagged `app` and launches it. `installer` is non-empty for one that installs from the user's own installer, and says which one. `install_state` is `idle`, `running`, `finished` or `failed`. `packages` is the feature whose system packages installing it needs (`winetricks`, see `GET /v1/system/packages`), or empty. Microsoft 365 also lists `apps: [{ref, name}]`, installed or not, so they can be picked before Office is.

### `POST /v1/launchers/{id}/install`
Creates the prefix, runs the winetricks steps, then the installer: silent for Ubisoft and EA, shown for Battle.net and Creative Cloud. A launcher with `installer` takes `{"installer": "/path/to/installer.exe"}`, or fails with `400 installer_needed`: Autodesk's Create Installer builds the install image and Mira runs its `Setup.exe` silently, with the wintrust and bcryptprimitives shims in the prefix. Imports games afterwards. A job (kind `install`). `409 install_running`. Events: `launcher.install.*`; `launcher.install.progress` (`progress` 0..1) when the installer reports how far along it is (Microsoft 365 does). An app's prefix uses `launchers.app_runner` (a build set there that isn't installed is downloaded first), or the default runner when that's empty, as it is by default.

### `POST /v1/launchers/office/apps`
Body `{"apps": ["word", "excel", ...]}`: Microsoft 365 apps to add to the installed ones, in one run of the Office Deployment Tool. While Microsoft 365 is installing (its prefix, or other apps), they're kept and added when that ends, answering `200 {"status": "queued"}`; a failed install drops them. Otherwise a [job](#jobs) (kind `install`, target `office`). `400 unknown_app`, `409 launcher_not_installed`. A failed run publishes `launcher.install.failed`.

### `POST /v1/launchers/{id}/import`
A [job](#jobs) whose result is `{added, updated}`. Battle.net games are found by their default folders, Ubisoft games by registry keys, EA games by `__Installer/installerdata.xml` and Creative Cloud apps by their folders. The job fails with `launcher_not_installed` when the launcher isn't installed.

### `POST /v1/launchers/{id}/open`
Body `{action?: "launch"|"install", ref?}`. Opens the launcher, or asks it to launch or install a game by store id (a Battle.net product code such as `WTCG`, a Ubisoft id or an EA offer id). Not tracked.

## Emulators

Each emulator is a source of its own: DuckStation, PCSX2, PPSSPP, RPCS3, shadPS4, KytyPS5, Dolphin, Cemu, Eden, Ryujinx, Azahar, melonDS, DeSmuME, xemu, Xenia Canary, Flycast, Mesen, Snes9x, bsnes, mGBA, ares, BlastEm, RMG, Vita3K, Ymir, Mednafen, Stella, MAME, Mupen64Plus, Redream, atari800, Hatari, FS-UAE, VICE, openMSX, UZDoom, EasyRPG Player, DOSBox Staging and ScummVM. Its games are the files (or, for RPCS3, shadPS4, KytyPS5, EasyRPG Player, DOSBox Staging and ScummVM, the folders; DOSBox starts a folder with the file named like it, else one that isn't its setup, and keeps one the user picks) in `<emulators.roms_root>/<name>`, which the user adds and Mira watches. They import as `<id>-<file>`, Ready, with runner `emulator:<id>`, which runs the emulator with the game's file. Dolphin, DeSmuME, ares, Snes9x and MAME come from the system's packages, and Ryujinx from CachyOS's package; the rest download from their releases page (GitHub or Forgejo), or BlastEm's from its site, into Mira's `tools/<id>` folder. A download that needs a library from the system's packages (bsnes's libao) asks for it, at install and at launch. With `emulators.fullscreen` (on by default) games start fullscreen. `emulators.<id>.bin` points at another copy, and one on `PATH` is found. MAME finds an arcade set by its zip's name in the folder. An emulator's AppImage found in a library folder isn't imported as a game: it becomes that emulator's program (when it has none) and its source is added. BIOS, firmware and keys are never downloaded. Removing an emulator keeps its games' files; deleting a game deletes its file and the files a `.cue`, `.gdi` or `.m3u` names.

### `GET /v1/emulators`
`[{id, name, maker, consoles, extensions, folder_games, installed, path, version, package, rom_dir, firmware: [{id, label, required, present}]}]`. `maker` groups emulators by who made the systems they run (`Sony`, `Nintendo`, `Sega`, `Microsoft`, `Atari`, `Computers`, `Game engines`, `Multi-system and arcade`), the same groups the Emulators settings use. `version` is the release Mira downloaded, `package` the system packages feature that installs it (see `GET /v1/system/packages`), empty for one Mira downloads.

### `POST /v1/emulators/{id}/install`
Downloads the latest release over Mira's copy and marks the source added. A [job](#jobs) (kind `install`) whose result is the emulator as above. A package emulator fails with the packages fix. `already_installing`.

### `POST /v1/emulators/{id}/files`
Body `{"paths": [...], "move"?}`: copies the files, and the ones a `.cue`, `.gdi` or `.m3u` names, into the emulator's folder, or moves them when `move` (default: the emulator's `emulators.<id>.add_mode`, else `emulators.move_added`, off), then imports. A [job](#jobs) whose result is `{added, updated, choose}`; `choose` lists added games whose start file Mira couldn't tell (`{id, name, files}`, its pick first), for the client to ask about and set with `PATCH /v1/games/{id}` `exe_path`. Fails with `wrong_files` when the emulator takes none of them.

### `POST /v1/emulators/{id}/import`
Imports its folder again. A [job](#jobs) whose result is `{added, updated}`.

### `GET /v1/emulators/{id}/existing`
Games the emulator had before Mira: `{dirs: [{path, games}], shortcuts: [{id, name, file}]}`. `dirs` are the game folders its own settings list (Dolphin, DuckStation, PCSX2, Azahar, Eden, Cemu, Flycast) outside its folders that hold games; `shortcuts` are desktop entries in the library that run one of its games.

### `POST /v1/emulators/{id}/existing`
Body `{"move": bool}`: takes them in. A desktop entry becomes that game, keeping its id, playtime and art. With `move` the files go into the emulator's folder; otherwise the folders are added to `emulators.<id>.game_dirs`, which Mira imports from and watches as well. A [job](#jobs) whose result is `{added, updated}`.

### `POST /v1/emulators/{id}/firmware/{firmware}`
Body `{"paths": [...]}`: puts a BIOS, keys or firmware where the emulator looks. A zip is unpacked (Switch firmware) and RPCS3 installs a `.PUP` itself. Returns the emulator.

### `POST /v1/emulators/{id}/open`
Opens the emulator alone, to change its settings. Not tracked.

### `GET /v1/games/{id}/emulators`
`[{id, name}]`: the other installed emulators the game could move to, sharing its console and taking its file.

### `POST /v1/games/{id}/emulator`
Body `{"emulator": "<id>"}`: moves the game's files into that emulator's folder. It keeps its id, art, tags and playtime. Returns the game. `already_there`.

## Mod managers
Windows mod managers that cover many games: `vortex` (Vortex) and `mo2` (Mod Organizer 2). Each is a source. Mira downloads it once into `~/.config/mira/tools/<id>`, and adding it to a Windows game makes it one of the game's `tool` [launch options](#launch-options), run in that game's prefix, where it sees the game's files and settings the way the game does.

### `GET /v1/mod-managers`
`[{"id", "name", "installed", "version", "games": [game ids it's on]}, ...]`.

### `POST /v1/mod-managers/{id}/install`
Downloads the latest release over Mira's copy and adds its source. A [job](#jobs). `404 mod_manager_not_found` for an unknown id.

### `POST /v1/games/{id}/mod-managers/{manager}`
Runs the winetricks verbs it needs in the game's prefix (Vortex: `vcrun2022`, `dotnetdesktop9`; Mod Organizer 2: `vcrun2022`), skipping a `vcrun` verb whose Visual C++ runtime the prefix's registry already has at that version or newer (Steam installs one as a common redistributable, and the verb's installer refuses to go over it), then adds it as the game's launch option with the manager's id. Mod Organizer 2's option opens the game's own instance (`-i "<name>"`), so it never asks which instance to make: an instance in `%LOCALAPPDATA%\ModOrganizer` whose `gamePath` is the game's folder, else a new one named after the game (` (<id>)` added when that name is taken) whose `ModOrganizer.ini` holds only `gamePath`, from which MO2 finds the game and fills in the rest. A job on the winetricks lane, since the verbs can take minutes. `409 not_windows_game` for a game without a prefix, `mod_manager_missing` while it isn't installed.

### `GET /v1/games/{id}/mod-managers/{manager}`
What removing it from the game would do, to show before asking: `{"deployed", "restored", "deleted": [{"path", "bytes"}], "bytes", "open"}`. `deployed` counts the files it put into the game's folders that would come out, `restored` the game files it set aside that would go back, `deleted` lists its folders that would go with their sizes (`bytes` is their total), and `open` says it's open for the game now. `404 game_not_found`, `mod_manager_not_found`.

### `DELETE /v1/games/{id}/mod-managers/{manager}`
Undoes what it did for the game, then takes it off. A [job](#jobs) (kind `mod_manager`, target the game) whose result is the game.

- Vortex: every file a `vortex.deployment*.json` record in the game's folders (or in a staging folder, for its other targets) says it deployed comes out while it's still Vortex's: a hard link to the staged copy, or a symlink into the staging folder. A file the user has replaced since stays. Game files Vortex set aside (`*.vortex_backup`) go back unless a file of that name is there again, and folders it made go once only its markers are left. Then its data goes: in the game's own prefix, all of `%APPDATA%\Vortex`; in a prefix other games share, only this game's `%APPDATA%\Vortex\<game>` and `downloads\<game>`, for Vortex's game ids that deploy into the game's folder (none when it never deployed). A staging folder moved elsewhere goes too when it holds Vortex's `__vortex_staging_folder` marker.
- Mod Organizer 2 deploys nothing into the game's folder. The instance in `%LOCALAPPDATA%\ModOrganizer` whose `gamePath` is the game's folder is deleted, and a portable instance in Mira's copy (`~/.config/mira/tools/mo2`) for this game loses its `ModOrganizer.ini`, mods, downloads, profiles and overwrite. Folders an instance keeps elsewhere stay.
- Unless another game in the same prefix has the manager, its keys come out of the prefix's `user.reg`: the `nxm:` link handler (`HKCU\Software\Classes\nxm`) when it opens Mira's copy of this manager, and for Mod Organizer 2 `HKCU\Software\Mod Organizer Team` and its link handler settings (`nxmhandler.ini`, `nxmhandler.log` in `%LOCALAPPDATA%\ModOrganizer`). That waits up to 10 s for everything running in the prefix to exit (Wine writes the file back when it does) and fails with `prefix_busy` (with a `hint`) before anything is deleted if something still runs.

`409 mod_manager_open` (with a `hint`) while it's open for the game, `game_running` or `game_busy` while the game runs or its files change. The job fails with `purge_failed` (with a `hint`) at the first file it can't delete or put back; the manager stays on the game, so removing it again carries on. A tool can't be opened while its game's files change (`409 game_busy`).

[Removing the source](#post-v1sourcesidremove) purges it from every game it was added to the same way, then deletes Mira's copy.

## Updates

### `GET /v1/updates`
What has a newer release: Mira itself, and the emulators, mod managers, store tools, umu, winetricks, rclone and runner builds Mira downloaded. Copies the system or the user installed aren't checked. One whose check failed (its source can't be reached) is listed with only `kind`, `id`, `name` and an `error`.

```json
[{ "kind": "mira", "id": "mira", "name": "Mira", "installed": "0.14.1", "latest": "v0.15.0",
   "url": "https://github.com/Mira-Launcher/Mira/releases/tag/v0.15.0" },
 { "kind": "emulator", "id": "duckstation", "name": "DuckStation", "installed": "latest", "latest": "latest", "url": "" }]
```

Mira's `latest` is the newest release that upgrades from the installed one directly: each release's notes end with `<!-- upgrades-from: v0.17.0 -->`, its oldest such version (none: any). When that isn't the newest release, `newest` names it, and a client updates again after restarting.

`?refresh=1` asks every source again instead of using its answer from the last ten minutes.

With `updates.every_commit`, Mira is offered the build of main's latest commit only when it has changes this copy lacks: GitHub's compare says the build is ahead and some file differs. A copy built from changes GitHub doesn't have yet, ahead of or beside main, or from a branch main has since merged unchanged, isn't offered it. A pull request's build is of GitHub's merge commit for it, which main never gets: it's compared by its branch's commit instead. When GitHub won't compare them (a rate limit), Mira's entry carries the `error` instead of an offer.

`kind` says how to install it: `emulator` through `POST /v1/emulators/{id}/install`, `tool` through `POST /v1/stores/{id}/setup` (or `POST /v1/runners/tools/{id}/setup` for `umu`, `winetricks`, `rclone` and `whisper`), `mod_manager` through `POST /v1/mod-managers/{id}/install`, `runner` through `POST /v1/runners/update` with `id` as the reference, `mira` through `POST /v1/updates/mira`. A `mira` entry's `install` says how this copy updates: `appimage`, `deb` or `rpm` by itself, `manual` for an install it can't replace (Arch, rpm-ostree, files it doesn't own), `none` for a build of your own. comet is a `tool` with `id` `gog`, since GOG's setup updates it; while GOG's gogdl is Mira's copy and comet isn't there yet (GOG set up before Mira fetched comet), it's listed with `installed` empty. Epic's EOS overlay isn't listed: it has no release to compare with, and Epic's setup updates it. A release that keeps its tag (DuckStation's `latest`) is newer when it was published later. `updates.check` says whether a client should ask.

### `POST /v1/updates/mira`
A [job](#jobs) of kind `mira_update` that downloads Mira's next release (`latest` above) and checks it against the SHA-256 GitHub lists for it; one with no such digest or a different one fails (`checksum_missing`, `checksum_mismatch`) and changes nothing. An AppImage is then swapped in place for the next start to run, which needs write access to its folder (`update_not_writable`). The result is `{"install": [argv...]}`: the command a client runs as root to install a downloaded `.deb` or `.rpm`, empty for an AppImage. mirad removes a package left behind when it next starts. With `updates.every_commit` on, it downloads the `dev` prerelease instead: CI's build of main's latest commit, which `GET /v1/updates` lists when it has changes this copy lacks, as above.

### `POST /v1/shutdown`
`202`, then mirad stops as on SIGTERM, for a client replacing it with a newer one. Games keep running and are adopted when it starts again.

`emulators.<id>.repo` switches an emulator Mira downloads to a fork: `owner/repo` or a GitHub link, or a Forgejo or GitLab releases API link. The fork's release then no longer matches what's installed, so it shows here as an update.

## Downloads

One game's links, downloaded with aria2 (a system package) into `.mira-downloads` in its Mira folder. Archives are then extracted, and so is what comes out when it's one archive alone (in however many volumes), such as a download service's zip of a release's `.rar`, up to three levels. A PC game's disc image (an `.iso` with a setup, a program or `autorun.inf` at its root) is opened like an archive; any other disc image, such as a console's, stays whole for its emulator. The result moves into the Mira folder, where the usual sorting and install take over. The game a scan finds where it was placed keeps the links as its `download_links`; one sorted elsewhere first (a ROM moved to its emulator's folder) doesn't. A program goes straight into Games or Applications under the name given, and with `downloads.auto_install` its installer runs if Mira can run it unattended. The queue survives a restart of mirad, continuing what's already on disk.

A link that only wraps another is read as the one it wraps: a URL lengthener or redirect page that carries the real address in its query, percent-encoded or in base64, and a URL shortener (bit.ly, tinyurl.com and the like), whose redirect leads to it. A link whose own path names a file (`Celeste.zip`) is taken as it is. The download service is sent the real address too.

With `downloads.torbox_key` set, torrents go through TorBox. Other links use it when it already has them ready, and fall back to it when they can't be read or their download fails. With `downloads.torbox_for_hosts` on as well (off by default), links to file hosts (MediaFire, MEGA, Pixeldrain and the like) go through TorBox first even when it doesn't have them ready, past the hosts' speed and daily limits, and fall back to the host only when TorBox can't take them; direct links and store downloads stay direct. Items Mira adds stay in the TorBox account.

### `GET /v1/downloads`
A list of `{id, name, folder, links, game_id, target, page, state, files, total, done, speed, unit, message, cancellable, password, error?, note?}`; `total`, `done`, `unit` (`bytes`), `message` and `cancellable` are the [shared record](#operations)'s, but `state` here is the download's own stage, listed below. `done` doesn't fall when a paused download is resumed. While its files are extracted into a game (`game_id`), the game is held, so a launch, move or delete of it is refused with `game_busy`. `target` is set for a store's install (an [itch.io game hosted on another site](#itchio)): `links` are then mirrors of one game, tried in order until one gives its files (directly or through the download service), and the game goes into `target`, over the version already there for an update, keeping files only the old version had, instead of into the Mira folder; `game_id` is the game it installs and `page` its page on the store (empty when it has none). When no link works it fails with `mirrors_failed`, naming the sites it tried, with a `link` fix to `page` when there is one. `state` is `queued`, `resolving`, `service`, `downloading`, `paused`, `retrying`, `extracting`, `password`, `failed` or `done`. `retrying` is a download the network dropped (a suspend, lost Wi-Fi): mirad queues it again by itself at `retry_at` (seconds since the epoch), waiting 15 s and doubling to 5 minutes, and it continues what's on disk. After 20 tries in a row it fails. Errors from the files themselves (a 404, a full disk) are `failed`. Each of `files` is `{name, source, total, done, state}`. While `state` is `service`, a download service is fetching it and `service` is `{name, progress}`. `error` is `{code, message, hint?, fix?}`, the error envelope's shape; `note` (the same shape) says up front what will slow it down: `host_daily_limit` when its files from Pixeldrain go past what's left of Pixeldrain's free daily allowance (6 GB, then about 1 MB/s), asked of Pixeldrain as it starts. While a TorBox key is set its `fix` is `{"kind": "download", "target": "<id>", "step": "service"}`, sending this download through TorBox. A finished download still lists its `files`. while `state` is `password`, `wrong_password` means the last one tried didn't open it.

Events: `download.changed` carries one of these whenever it changes, and `download.removed` carries `{id}`.

### `POST /v1/downloads/check`
`{"links": ["..."]}` answers `{"files": [{name, size, source}]}` without downloading. A dead link is ignored when another link gives a file of the same name. `400` when a link can't be used: `invalid_links` for anything but http, https or magnet, `link_is_a_page`, `link_not_found`, `link_unreachable`, `link_unreadable`, or, with no service set up, `service_needed` for a torrent.

### `POST /v1/downloads`
`{"links": ["..."], "name"?: "...", "password"?: "...", "folder"?: "..."}` queues a game and answers `201` with it. Without a name, it's guessed from the link and then from the first file's name once the links are read. `password` is tried before the saved ones. `folder` is one of `mira_folders` (`400 invalid_folder` otherwise); without it, `default_mira_folder`, else the Mira folder in the home folder.

itch.io game pages (`https://author.itch.io/game`) are games, not files: each must be free now and not only in a sale (`400 not_free`, `on_sale`). Signed in to itch.io, each is added to `itch.games`, listed under itch.io, and installed through butler as `POST /v1/library/install` does, answering with the last one's job. Otherwise its Linux download, else its Windows one, is queued here without an account. `POST /v1/downloads/check` answers such links with their titles.

### Controlling a download
- `POST /v1/downloads/{id}/pause` and `POST /v1/downloads/{id}/resume`
- `POST /v1/downloads/{id}/retry`: one that failed, or a `retrying` one now
- `POST /v1/downloads/{id}/service`: starts it again through the download service, dropping what it downloaded directly. `409` with `service_needed` when no service is set, `already_through_service`, `download_busy` while it looks up its files, or `already_downloaded` once its files are in
- `POST /v1/downloads/{id}/front`: moves a queued one ahead of the others waiting
- `POST /v1/downloads/{id}/password`: `{"password": "..."}` tried at once on one waiting for it, else kept and tried, before the saved ones, when it's downloaded (`400 invalid_password` when empty). One waits only when no saved password opens it either. A password that works is saved and tried on later archives.
- `DELETE /v1/downloads/{id}`: cancels it and deletes what it downloaded. A finished one just leaves the list.

These answer `404` for an unknown id, `409` when it isn't in a state to do that.

### `PATCH /v1/downloads/{id}`
Body `{"name"?, "destination"?}`. Renames a download, or picks where it goes once extracted: a library or Mira folder, or a folder in one (`""` for its Mira folder). A program is set up from there. Errors: `400 invalid_name`, `400 invalid_destination`, `409 download_busy` once it's extracting or done, `409 store_download` for a store's install (its folder is the store's).

### `GET /v1/downloads/passwords`, `PUT /v1/downloads/passwords`
The saved archive passwords as a list of strings, most recently working first. `PUT` takes `{"passwords": ["..."]}` and replaces them.

## Sources

### `GET /v1/sources`
Every source, in sidebar order: stored ones by `position` first, then the rest in default order. `added` is true for `local` always. `in_library` off keeps the source's games off a client's library page; they're still imported, listed and shown on the source's own page. `games` counts the games it owns. `in_hidden_sidebar` is whether hidden mode's sidebar lists it. While `hidden_sidebar_mirrors` is true, that's `in_sidebar`; the first change made in hidden mode gives it a copy of its own, which changes to `in_sidebar` no longer touch, even once the two match again. `{"sources": [{"id": "steam", "added": true, "in_library": true, "in_sidebar": true, "in_hidden_sidebar": true, "position": 0, "imported_at": 1760000000, "games": 12}], "hidden_sidebar_mirrors": true}`

### `PATCH /v1/sources/{id}`
Body may hold `added`, `in_library`, `in_sidebar` and `in_hidden_sidebar` (booleans); other keys are ignored. Setting `in_hidden_sidebar` while hidden mode mirrors first copies the whole list for it. Returns the source as above and publishes `sources.changed`. `404 unknown_source` for an id not in the list, `409 source_busy` for `added: true` while the source is still being removed.

### `PUT /v1/sources/hidden-sidebar`
Body `{"mirrors": true}` makes hidden mode's sidebar list what the normal one does again, dropping its own list; `false` gives it a copy of the list as it is now (nothing changes if it has one already). Returns `{"hidden_sidebar_mirrors": ...}` and publishes `sources.changed`. `400 invalid_body` without a boolean `mirrors`.

### `PUT /v1/sources/order`
Body `{"order": ["gog", "local"]}`. Unknown ids are dropped and the rest get positions 1, 2, ... in that order. Returns `{"ok": true}` and publishes `sources.changed`.

### `GET /v1/sources/{id}/removal`
What removing a source would do:

```json
{ "source": "ubisoft", "games": [ { "id": "ubisoft-5595", "name": "Trackmania",
    "deletes": "/home/me/Mira/prefixes/ubisoft-connect/drive_c/.../Trackmania" } ],
  "program_dir": ".../drive_c/Program Files (x86)/Ubisoft/Ubisoft Game Launcher",
  "in_program_dir": [], "packages": [], "uninstall": [], "data": [],
  "kept": [ "/home/me/Mira/prefixes/ubisoft-connect", ".../Ubisoft Game Launcher/savegames" ],
  "signs_out": false, "tools": [] }
```

`tools` lists a store's tools Mira downloaded, each `{name, path}` (GOG's gogdl and comet, Epic's legendary and the EOS overlay: `[{"name": "gogdl", "path": "~/.config/mira/tools/gog"}, ...]`), deleted after its games are uninstalled and the account signed out. A copy on `PATH` or set by a `<store>.*_bin` setting is left alone.

`in_program_dir` names the games installed inside a launcher's `program_dir` (Ubisoft's `games/`), which deleting the launcher itself takes too. `deletes` is empty for games that are only dropped from Mira (Steam, Lutris and Humble own their files). For an emulator, `roms` counts its games in Mira's folders, which the user keeps, deletes or moves, `move_to` lists the installed emulators that take all of them, and `rom_folder` is its ROM folder (empty when it has none). For an emulator, `program_dir` is Mira's download of it, `packages` the system packages it came from with `uninstall` the command removing them (empty on a distro Mira doesn't know), and `data` its settings, saves and caches. For a [mod manager](#mod-managers), `program_dir` is Mira's copy and `purged` lists the games it was added to, each `{id, name}`, which it's removed from as `DELETE /v1/games/{id}/mod-managers/{manager}` does; `purged` is empty for any other source.

### `POST /v1/sources/{id}/remove`
Uninstalls the source's games (through the store tool, or by deleting a folder inside a Mira folder), keeps a launcher's program folder unless `delete_data` is set, signs out, deletes the store tools Mira downloaded, removes the games from Mira and turns the source off, so a later scan doesn't add it back. An emulator's download is deleted, and its `data` too when the body is `{"delete_data": true}`; its packages are left for the client to uninstall as root. Its games in Mira's folders are kept, deleted with `"delete_roms": true`, or moved with `"move_roms_to": "<emulator>"` (one of `move_to`, else `cant_move`) to that emulator, where they stay in the library; a game that fails to move keeps its file. `"delete_rom_folder": true` also deletes `rom_folder` whole, files Mira didn't import included, along with `delete_roms` when it holds games (the GUI sends both for *Delete*). None of its games may be running or busy (`game_running`, `game_busy`). A mod manager is purged from each of its `purged` games first (a game it fails on loses it all the same, reported in `problems`); `409 mod_manager_open` while it's open for one of them, `game_running` or `game_busy` while one runs or its files change. Prefixes are never deleted. A [job](#jobs); a failed step is reported and the rest still run: `{"removed": 3, "problems": []}`. Answers 409 `source_busy` while the source is importing or its tool is being set up.

### `GET /v1/sources/{id}/runner`
The runner a source's games use: `{"runner_ref", "games", "differing"}`. `games` counts its Windows games and `differing` the ones on another runner. For Epic, GOG, itch and Amazon this is `<id>.runner`, the default for their games with no runner of their own (empty falls back to `default_runner.windows`). For a launcher it is the runner of its prefix, which its games share. `400 no_runner` for Steam, Lutris and Humble; `409 launcher_not_installed`.

### `POST /v1/sources/{id}/runner`
Body `{"runner_ref", "apply_to_games"?}`. `runner_ref` is `kind:name`, `auto` or empty, and must resolve to an installed build. A store's default changes, plus every Windows game from it when `apply_to_games` is true. A launcher and the games in its prefix always change together. Returns the new state as above and publishes `game.updated` for each game it moved.

## Desktop entries

Imports existing `.desktop` entries as games. Mira's own `mira-<id>.desktop` entries are controlled by the `desktop_entries.*` settings; a hidden game gets none unless `desktop_entries.hidden_games` is on (off by default), so with it off hiding a game removes its entry and showing it again adds it back. Nothing is imported automatically.

### `GET /v1/desktop-entries/candidates`
Entries from `$XDG_DATA_HOME/applications`, `$XDG_DATA_DIRS`, the Flatpak export directories and `desktop_import.extra_dirs`:

```json
[{ "id": "com.spotify.Client", "name": "Spotify", "icon": "com.spotify.Client",
   "command": "com.spotify.Client", "flatpak": true, "app": true }]
```

`id` is the desktop file ID. `command` is the program it runs, or a Flatpak's app id. `app` is true when its `Categories` don't include `Game`. Skipped: non-applications, `NoDisplay` or `Hidden` entries, Mira's own entries, Steam game shortcuts, and entries already in the library.

### `POST /v1/desktop-entries/import`
Body `{"ids": [...], "apps"?: [...]}`. The ids also in `apps` are tagged `app`; the others are games (re-importing one as a game takes the tag off). A Flatpak entry becomes `flatpak run <app-id>`. Anything else uses its `Exec=` line with field codes removed. The command is stored as an absolute `exe_path`: a bare one is looked up on `PATH` when importing, and an entry whose command isn't installed isn't offered. Imported games are native, keep the entry's id in `source_ref`, and get a `desktop_entries.enabled: false` override, since the app already has a menu entry. Importing the same entry again updates it and keeps that override if it's set. Returns `{"added": 1, "updated": 0}`.

### `POST /v1/desktop-entries/sync`
Rewrites Mira's own desktop entries now.

## GameMode

### `GET /v1/system/packages[?for=]`
The system packages Mira's features use and which are missing, for this distribution. `for` is `wine` (Wine, winetricks), `winetricks` (cabextract, unzip: winetricks verbs and store launchers like Microsoft 365), `adobe` (zstd, to unpack AdobeWine), `archives` (7-Zip), `performance` (GameMode, MangoHud), `controllers` (the SDL3 library, for big screen), `vulkan` (the Vulkan loader, and the driver for each GPU found under `/sys/class/drm`: Mesa's for AMD and Intel, NVIDIA's own for NVIDIA, which has no package Mira installs; a driver counts as there when its ICD manifest is in a `vulkan/icd.d` folder) or `browser` (any browser HTML games can run in, offering Chromium; asked for only by name) or `ssh` (OpenSSH, for save remotes over SSH; likewise); without it, all of them but those two. Returns `{"distro", "family", "missing": [{"tool", "package", "purpose"}], "unavailable": [{"tool", "purpose"}], "install": [argv...], "multilib", "restart"}`. `unavailable` lists what's missing with no package on this distribution (on Debian and Ubuntu, a name `apt-cache` doesn't know). `family` is `arch`, `debian`, `fedora`, `suse`, `ostree` (Bazzite, Silverblue: layered with rpm-ostree, so `restart` is true), `steamos` or `unknown`. `install` is the command that installs the missing packages, for a client to run as root (`pkexec`), and empty when nothing's missing or Mira has no way to install them (SteamOS, unknown). On Arch, when a missing package comes from the multilib repository and `/etc/pacman.conf` has it off, `multilib` is true and `install` turns it on and updates the system first (`sh -c <script> mira-enable-multilib <packages...>`), so a client asks before running it; the packages still end the command. Running winetricks or installing a launcher that uses it fails with `missing_packages` and fix `{"kind": "packages", "target": "winetricks"}` until they're there, and an HTML game fails the same way with target `browser` while no browser is installed.

### `GET /v1/system/detect`
What Set up Mira shows it found, in one reply: `{"steam": {...}, "lutris", "heroic", "gamemode": {"installed", "daemon_running"}, "vulkan": {...}}`. `steam` is `GET /v1/steam/accounts`'s reply with `games` from `GET /v1/steam/installed`; `lutris` and `heroic` say whether there's one to import from (`GET /v1/lutris`, `GET /v1/heroic`); `vulkan` is `GET /v1/system/packages?for=vulkan`, so a missing driver comes with its install command.

### `GET /v1/gamemode/status`
`{"installed": true, "daemon_running": false}`. `installed` means `gamemoded` or `gamemoderun` is on `PATH`; `daemon_running` means GameMode owns its D-Bus name. With `launch.gamemode` on, an unreachable daemon is logged and the game still launches.

### `GET /v1/display`
The primary monitor, for a game's `display.hdr` and `display.resolution`: `{"supported": true, "output": "DP-3", "hdr": false, "modes": ["2560x1440@165", "1920x1080@60"]}`. `hdr` is whether it can do HDR; `modes` are the values `display.resolution` takes, largest and fastest first. Off Plasma on Wayland, or with no monitor found, it's `{"supported": false}`.

## Metadata

Store info is cached in `cache.db` in the config directory, and art as files under `artwork/<id>/`, with `cache.db` pointing at each slot's file. All of it can be fetched again, so a damaged `cache.db` is started over. Sources:

- **Steam games**: Steam's store API, review summary and CDN art (`cover`, `hero`), plus the ProtonDB tier. No key needed.
- **GOG, itch and Amazon**: cover and hero from GOG Galaxy's games database, with nile's cached art as a fallback for Amazon.
- **Everything else**: [SteamGridDB](https://www.steamgriddb.com) by name (`cover`, `hero`, `logo`, `icon`) when `steamgriddb.api_key` is set. Without a key, art comes from the Steam game it is (its `identity`), which with `metadata.steam_by_name` can be the Steam game of its exact name. If nothing is found, the fetch fails with `no_steamgriddb_key`.

With a key, SteamGridDB also adds alternates for every game in `art_candidates`, without replacing store art, except a game whose `metadata.steamgriddb_id` is `-1` (not on SteamGridDB), which isn't looked up there. `metadata.steam_by_name` (on by default) looks up a ProtonDB tier by name for non-Steam games, and Steam's reviews and tags for a Steam game of exactly the same name. A game's `metadata.steam_appid` replaces the name match.

Art is shrunk as it's saved to fit its slot (`metadata.art_size`: `auto`, `compact`, `high` or `original`): a cover within 900x1350, a hero within 1920 wide, a logo within 800 and an icon within 256, or about two thirds of that when compact. `auto` is high, or original on a 4K or larger screen, and original is never shrunk. It's saved as JPEG, or PNG when it has transparency. A JPEG that already fits is kept as downloaded.

New games are fetched when first added, through a queue of six workers. Tracked games go before store titles. `metadata.fetch` (on by default, set only in `settings.toml`) turned off stops automatic fetching. Details (store info, reviews, ProtonDB tier) older than `metadata.refresh_days` are fetched again on start, without the art. `details_fetched` is when they last were.

The routes below that take a game's `{id}` (metadata, artwork, candidates, thumbs, matches and match) also take a store title that isn't installed, by the id it gets once installed (`<source>-<ref>`), as long as that source's stored list (`GET /v1/library`) has it; `404 game_not_found` otherwise. A title's art is picked, uploaded and removed like a game's. With no SteamGridDB match recorded yet (its cover came from its store), its candidates are looked up by its title.

### `GET /v1/games/{id}/metadata`
The cached JSON: `source`, `fetched_at`, `details_fetched`, and whichever of `steam`, `steam_reviews`, `epic`, `protondb`, `artwork` (the cover), `hero`, `logo` and `icon` were found. Art entries look like `{"file", "content_type", "source", "candidate_id"?, "chosen"?}`; `chosen` marks a slot the user picked. `art_candidates` maps each slot to `[{"id", "url", "thumb", "width", "height", "style", "nsfw"}]`; adult art is only listed with `steamgriddb.nsfw` on and is never picked by default. A refetch keeps the art SteamGridDB's top result gave a slot while the match (`steamgriddb_id`) stays the same, since that order changes as art is added and voted on. `steam` includes `controller_support` (`"full"`, `"partial"` or `""`) from Steam's store, and `screenshots` (full-size image URLs) with `screenshot_thumbs` (their 600x338 thumbnails, in step; absent from metadata fetched before they were kept, where a client uses the full image). `anticheat`, when AreWeAntiCheatYet lists the game (by its Steam appid, a Steam game's or its umu `GAMEID`'s, else its exact title) and `anticheat.check` is on, is `{"status", "anticheats", "url"}`: `status` is `Supported`, `Running`, `Planned`, `Broken` or `Denied`. The list is downloaded from `anticheat.database_url` when Mira starts and its copy is over a week old. `404` when nothing is cached.

### `GET /v1/games/{id}/artwork?type=`
The cached image for a slot (`cover` by default). `404` if that slot isn't cached.

### `POST /v1/games/{id}/artwork?type=`
Body `{"candidate_id": <id>}`. A job (kind `artwork`) that switches a slot to a cached candidate. Only candidate ids are accepted, never URLs. A metadata refresh keeps the pick; picking again is the only way to change it. With `steam.sync_art` on, a Steam game's picks (this, an upload or a removal) also go into Steam's `userdata/<id>/config/grid/` before the event. Events: `game.artwork_selected`/`artwork_select_failed`.

### `PUT /v1/games/{id}/artwork?type=`
The body is a PNG or JPEG of up to 32 MB that becomes the slot's image (`cover`, `hero`, `logo` or `icon`), fitted like downloaded art and kept through refreshes like a pick, with `"source": "upload"`. A job (kind `artwork`) with the same events as picking a candidate. Fails with `missing_image` for an empty body, `unsupported_image` for anything else or an image that can't be read, `413 image_too_large` over the limit.

### `DELETE /v1/games/{id}/artwork?type=`
Leaves the slot with no image, so clients draw their placeholder: the slot becomes `{"source": "none", "chosen": true}` with no file and is kept through refreshes like a pick, and a store title without a cover isn't fetched again for it. Picking or uploading again replaces it. A job (kind `artwork`) with the same events as picking a candidate.

### `POST /v1/games/{id}/artwork/candidates?type=&page=&request=[&style=][&adult=1]`
Fetches one page (50) of SteamGridDB art for a slot, starting at page 0, and adds it to `art_candidates`. `style` narrows it to one of SteamGridDB's styles for the slot (covers: `alternate`, `blurred`, `white_logo`, `material`, `no_logo`; heroes: `alternate`, `blurred`, `material`; logos: `official`, `white`, `black`, `custom`; icons: `official`, `custom`), and `adult=1` to adult art, which needs `steamgriddb.nsfw`. Event: `game.artwork_candidates_ready` with `{id, type, page, request, total, candidates}`, where `total` counts what matches; unfiltered page 0 adds the whole list's counts, `styles` (`{style: count}`, styles with none left out) and `adult`. On failure `code` and `error` (`no_steamgriddb_key`, `no_steamgriddb_match`, `steamgriddb_unreachable`, `invalid_style`, `adult_art_off`). `no_steamgriddb_match` only when SteamGridDB answered with no match; a search it didn't answer is `steamgriddb_unreachable`. mirad sends SteamGridDB at most 4 requests at once, each retried. `request` is echoed back so a caller can match its answer.

### `POST /v1/games/{id}/artwork/thumbs?type=`
Body `{"candidate_ids": [...]}`, 1 to 64 ids. Caches a preview for each, in parallel. Event: `game.artwork_thumbs_ready` with `{id, type, ready, failed}` and `error` if the whole batch failed.

### `GET /v1/games/{id}/artwork/thumb?type=&candidate_id=`
One cached preview. `404 thumb_not_cached` until fetched.

### `DELETE /v1/artwork/thumbs`
Deletes all cached previews (`204`). The GUI calls it on quit, and `mirad` clears them on start and stop.

### `DELETE /v1/games/{id}/artwork/thumbs`
Deletes one game's cached previews (`204`). The GUI keeps them until it quits, when it clears them all.

### `POST /v1/games/{id}/metadata/refresh?announce=`
Fetches one game again, even with `metadata.fetch` off. Mira does this by itself when what a game is found by changes (see `PATCH /v1/games/{id}`), and for every game without a cover when a SteamGridDB key is set or `metadata.fetch` is turned back on. Events: `game.metadata_ready`/`metadata_failed` with `code`, `error`, and the error's `hint` and `fix` when it has them. With `announce=1`, a failure also publishes a `notification`, except for `no_steamgriddb_key`.

### `GET /v1/metadata/search?q=`
Titles on Steam with that name, best first: `{"query", "matches": [{appid, name}]}`.

### `GET /v1/games/{id}/metadata/matches[?q=]`
SteamGridDB's matches for the name (or `q`): `{query, chosen, matches: [{id, name, release_date?}]}`. `chosen` is 0 when the top match is in use.

### `POST /v1/games/{id}/metadata/wrong-match`
Moves to the next SteamGridDB match, saves it as `metadata.steamgriddb_id` and fetches again. `202 {status, match}`, or `409 no_more_matches`.

### `POST /v1/games/{id}/metadata/match`
Body `{"steamgriddb_id": N}`. Uses that SteamGridDB game from now on; `0` goes back to the top match. A game is fetched again (`202`). A store title has no overrides, so its record keeps the match as `steamgriddb_id`; its SteamGridDB candidates are dropped, its current art stays, and `game.metadata_ready` follows at once (`200 {status: "matched"}`).

### `POST /v1/games/metadata/refresh`
Body `{"ids": [...]}`. Fetches each of these games again, like `POST /v1/games/{id}/metadata/refresh` without `announce`. Unknown ids are skipped. A job (see [Jobs](#jobs)) of kind `metadata`: `job.progress` counts games as their fetches end, and the result is `{"refreshed", "failed"}`. Each game still sends its own `game.metadata_ready`/`metadata_failed`.

### `POST /v1/games/metadata/refresh-missing`
The same, for every game without a cover.

## Achievements

A game's achievements as its store last listed them, cached in `cache.db` and refreshed on request, after a tracked session of the game ends (for Steam games only with `steam.track_process`), never on a timer. A game whose store listed none within the last week isn't asked again after playing. `achievements.enabled` (on by default) turns refreshing off; what's cached still answers. Sources:

- **Steam games** (`runner_ref` `steam:<appid>`): every definition from Steam's `appcache/stats/UserGameStatsSchema_<appid>.bin` and the account's progress from `UserGameStats_<account>_<appid>.bin`, which Steam writes for games it has run on this computer. The account is `steam.steamid64`, else the one Steam signed in last. Without those files, Steam's Web API when `steam.web_api_key` and `steam.steamid64` are set, else an empty list. Rarity comes from Steam's global percentages, which need no key. Unlocking stays with the Steam client.
- **GOG games**: GOG Galaxy's gameplay API (`gameplay.gog.com/clients/<product id>/users/<user id>/achievements`) with the account gogdl signed in, rarity included. Undocumented, so a change on GOG's side fails the refresh rather than anything else. Signed out, the error's fix is `{"kind": "source", "target": "gog", "step": "login"}`.
- **Epic games**: `legendary achievements <app> --json` (Legendary 0.21.1 or newer; an older one fails with `legendary_too_old` and a fix to set the source up again), in Epic's own order from Legendary's metadata cache, with rarity and XP. A game without Epic achievements is an empty list.

Text is in the system language (`LC_ALL`, `LC_MESSAGES`, `LANG`), falling back to English.

### `GET /v1/games/{id}/achievements`
`{source, fetched_at, total, unlocked, items: [{key, name, description, hidden, unlocked, unlocked_at, rarity, xp, icon}]}`, items in the store's order. `unlocked_at` is unix seconds (0 while locked or when the store doesn't say), `rarity` the percent of players who have it (-1 when unknown), `xp` Epic's points (0 elsewhere). A `hidden` achievement keeps its name and description: a client masks it until unlocked. `icon` is a version for the icon endpoint, empty when the achievement has no icon. `404 no_achievements` before the first refresh, `400 no_achievements_source` for a game whose source has none. While `achievements.enabled` is off, this route, the refresh and the icon answer `400 achievements_off`; the cached lists are kept for when it's turned on again.

### `POST /v1/games/{id}/achievements/refresh`
Asks the game's store again. A job (kind `achievements`) whose result is `{id, total, unlocked, changed}`. Event: `game.achievements_ready {id, total, unlocked}` when the list changed and isn't empty.

### `GET /v1/games/{id}/achievements/icon?key=&state=locked|unlocked`
One achievement's picture (`unlocked` by default; a store with one picture uses it for both), downloaded the first time it's asked for, a few at a time, fitted within 128x128 and kept under `artwork/<id>/achievements/`. Icons no longer listed are deleted on refresh, and all of them with the game's other art. `404 achievement_not_found`, `404 icon_not_found`, `502 icon_download_failed`.

## Voice typing

Speech to text for big screen's search, off until `voice.mode` picks where it runs:

- **`managed`**: whisper.cpp's `whisper-server`, which Mira downloads only when asked (`POST /v1/runners/tools/whisper/setup`, from whisper.cpp's GitHub builds, checked against GitHub's sha256) with the `voice.local_model` model (`tiny`, `base` or `small`, the q5_1 builds from whisper.cpp's Hugging Face repository, checked against their published sha256) under `$XDG_CACHE_HOME/mira/whisper`. Updates lists it with the other tools.
- **`server`**: the user's own server, here or elsewhere, at `voice.url`, with `voice.api_key` sent as a bearer token and `voice.model` as the model's name when set. A whisper.cpp server (its `/inference` path) and OpenAI's API (`/v1/audio/transcriptions`, and servers that copy it) both work. mirad sends the request, so the key never reaches a client.

For `managed`, mirad starts the server for the first recording, on a unix socket in its runtime folder with the system language (`-l`) and half the cores up to 8, and stops it after 10 minutes unused, when mirad stops, or for a different model. A server a killed mirad left behind is stopped the next time one starts.

### `GET /v1/voice`
`{mode, ready, running, error}`: whether voice typing can run now (the server and model are there, or an address is set), and whether mirad's own server is running. While it can't, `error` is what `POST /v1/voice/transcribe` would answer (`voice_off` or `voice_not_set_up`, with its hint and fix).

### `POST /v1/voice/transcribe`
The body is the recording as a WAV file, up to 10 MB. mirad posts it to the server as multipart `file` with `response_format=json`, waits up to a minute, and answers `{"text"}` with the server's text, its spaces and line breaks trimmed off the ends. `400 invalid_audio` for an empty or larger body; `409 voice_off` while `voice.mode` is `off`, or `server` without an address (fix `voice.url`); `409 voice_not_set_up` before a `managed` setup; `502 transcribe_failed` when the server can't be started or reached (curl's reason goes to mirad's log) or answers an error, its message then carrying the server's own reason, with the fix `voice.api_key` when it answered 401 or 403, else `voice.url`.

## Saves

Where each game keeps its saves comes from a list of save locations, downloaded from `saves.manifest_url` and indexed in `cache.db`. Only the list's data is used (by default the [ludusavi-manifest](https://github.com/mtkennerly/ludusavi-manifest) project's, MIT); finding, backing up and syncing the files is Mira's own. It's fetched the first time something needs it, then at most once a day when something does, never on a timer; after a failed fetch, not again for an hour. An update sends the last ETag and asks for a compressed transfer, and a download identical to the indexed one isn't indexed again. Entries that list no save files and no registry keys are left out, so a game whose entry has only install or launch info has none.

A game's entry is found by the first of: its `saves.manifest_name` (an entry no longer in the list is skipped), its Steam app id (`runner_ref` `steam:<appid>`, else `metadata.steam_appid`, also matching an entry's extra Steam ids), its GOG product id, its Lutris slug (as the entry's Lutris id, then read as a name), then its exact name. Names compare in lower case, without ™ ® © or apostrophes, other punctuation read as spaces. Aliases lead to the entry they name. There's no matching by similarity.

### `GET /v1/games/{id}/saves`
`{enabled, status, entry, match, locations: [{pattern, path, files, bytes, skipped, extra, problem?}], snapshots: [{id, taken_at, reason, files, bytes, pinned}], last_error?, cloud, doing, folders: {install, prefix}}`, answered from the index and the disk without the network (it starts a fetch of the list when that's due). `entry` is the list's entry for the game and `match` the rule that found it (`setting`, `steam`, `gog`, `lutris` or `name`), both null when none did. `folders` are the game's install folder and prefix (the folder holding `drive_c`, empty for a native game), where a screen can start a folder picker for `saves.extra_paths`. `status`:

- `kept`: Mira backs up its saves and has at least one backup.
- `ready`: save files were found.
- `no_files`: the game has save locations, but nothing is there yet.
- `no_entry`: no save locations are known for it on this system: no entry, or one whose locations are all for another system or store. `saves.extra_paths` adds the game's own.
- `registry_only`: its entry keeps saves only in the Windows registry, which Mira doesn't back up: restoring a prefix's `user.reg` would also roll back every other setting in the prefix.
- `steam_cloud`: a Steam game the Steam client starts (`steam.launch_mode` `steam`) whose saves Steam Cloud keeps, while `saves.skip_cloud` is on.
- `off`: `saves.enabled` is off for the game (`enabled` false).

`locations` are the entry's save locations that apply to the game, then its `saves.extra_paths`: those whose `when` allows its system (Wine and Proton count as `windows`) and, for a Steam, GOG or Epic game, its store; a location tagged only `config` (settings, not saves) is left out. `path` is the location with the game's folders filled in, and `extra` marks one from `saves.extra_paths`. A web game's saves are its browser's storage in its data folder, for the browser it's pinned to: Chromium's Local Storage and its own origin's IndexedDB, Firefox's `storage/default` folder for its origin. Extensions' storage in the same profile isn't counted. The same folder named twice (by the list and the store, say) is listed once. A location that would take a whole prefix, home or user folder or one of their shared folders (AppData, Documents, `~/.local/share`) whole has `problem: "too_broad"` and isn't read; one using a folder the game doesn't have (a Windows folder for a native game) has `problem: "unknown_placeholder"`. Placeholders are the list's (`<base>`, `<prefix>` (Mira's own: the folder holding `drive_c`), `<root>`, `<home>`, `<winAppData>`, `<winLocalAppData>`, `<winLocalAppDataLow>`, `<winDocuments>`, `<winPublic>`, `<winProgramData>`, `<winDir>`, `<xdgData>`, `<xdgConfig>`, `<storeUserId>`, `<storeGameId>`, `<osUserName>`, `<game>`), GOG's (`<?INSTALL?>`, `<?APPLICATION_DATA_ROAMING?>`, `<?APPLICATION_DATA_LOCAL?>`, `<?APPLICATION_DATA_LOCAL_LOW?>`, `<?DOCUMENTS?>`, `<?SAVED_GAMES?>`) and Epic's (`{installdir}`, `{appdata}`, `{roaming}`, `{locallow}`, `{userdir}`, `{usersavedgames}`). In a prefix they're read in the Windows user folder (`steamuser` once Proton made it, else `$USER`), case ignored, Wine's older "Application Data" and "My Documents" tried too; a Steam game's prefix is its `compatdata/<appid>/pfx` and its `<root>` both its library folder and Steam's own. A folder that matches brings every file under it. Symlinks inside a save folder aren't followed and are listed in `skipped`; Wine's `dosdevices` is never entered. Locations are listed whatever the status.

`snapshots` are the game's backups, newest first: `id` names it (the UTC time it was taken, such as `20261021T143005Z`), `taken_at` is unix seconds, `reason` is `first` (before the game's first launch with Mira keeping its saves), `after_play`, `manual`, `before_restore`, `before_cloud_download`, `before_update` (before its store updated it), `before_delete` (before its prefix was deleted with the game) or `before_native` (from its prefix as it turned native, see `PATCH /v1/games/{id}`), and `files` and `bytes` are what it holds; a `pinned` one is kept whatever `saves.keep` says. `last_error` (`{code, message, hint?, at}`) is why the last backup after play failed, until one succeeds. `doing` is what's being done with the game's saves now (`backing_up`, `restoring`, `syncing`, `uploading`), or empty; `game.saves_activity` says when it changes.

An absolute path set in a game's `saves.extra_paths` (`PATCH /v1/games/{id}/config`) is stored written against the game's folders when it lies in one, so it follows the game when it or its prefix moves: `<base>/...` inside its install folder, `<home>/...` inside a Windows game's prefix user folder or a native game's home folder, `<prefix>/...` elsewhere in its prefix, the deepest that fits. Paths are glob patterns: a folder name with `*`, `?` or `[` in it is written `[*]`, `[?]`, `[[]`.

Backups go to `saves.backup_root`, or a `saves` folder in the default Mira folder when that's empty, one folder per game id, so a removed game added back under its id finds them. Backups made before either changed stay where they are and are still listed, restored, pinned and deleted from there: a game's backups are read from its folder in the current place and in `saves` of every Mira folder. Each is `<id>/files/<root>/<path>` plus a `snapshot.json`, where `root` is one of the game's folders (`install`, `prefix`, `prefix_user`, `steam_library`, `steam`, `home`) and `path` is inside it, so a backup still restores to the right place after the game or its prefix moved. Copies keep each file's modified time; a file unchanged since the previous backup is a hard link to its copy there, so ten backups of a save set where one file changes take about one copy plus the changes. A backup is taken after each session of a game whose saves Mira keeps, unless nothing changed (the same files, sizes and modified times); it isn't taken while the game runs, moves or is deleted. The newest `saves.keep` backups taken after play or by hand are kept, plus pinned ones (not counted), plus the copies taken before a restore or a cloud download that are newer than the oldest of them. A game whose saves are over `saves.max_mb` isn't backed up or synced with a remote (`saves_too_large`, naming the location holding the most); one whose disk is short of room fails with `saves_disk_full`. Each publishes `game.saves_changed {id}`, as does a failure after play.

### `POST /v1/games/{id}/saves/backup`
Backs up the game's saves now, whatever `saves.enabled` and `saves.skip_cloud` say. A [job](#jobs) (kind `saves`, target the game) whose result is `{snapshot, taken}`: the new backup, or with `taken` false the newest when nothing changed. Fails with `saves_not_found` when no save files were found, `saves_too_large`, `saves_disk_full`, `saves_failed`, or `game_running`/`game_busy`/`saves_busy`.

### `POST /v1/games/{id}/saves/restore`
`{"snapshot": "<id>"}` puts that backup's files back where the game keeps them now, with their modified times, by their folders (`root`), so they land in the game's current folder or prefix and its current Windows user. Files the backup doesn't hold are left alone. What's there is backed up first (reason `before_restore`), so a restore can be undone by restoring that one. A [job](#jobs) (kind `saves`, target the game) whose result is `{restored, files, undo}`: `undo` is the backup holding what was replaced, the newest one when nothing had changed since, or null when there were no saves. `404 snapshot_not_found` for an unknown backup. Fails with `saves_unplaceable` before writing anything when the game no longer has a folder the backup needs (a prefix, for a game now native), with the backup's errors when the first copy can't be taken, or with `game_running`/`game_busy`/`saves_busy`. Publishes `game.saves_changed`.

### `POST /v1/games/{id}/saves/folders`
`{"add": "<path>"}` adds one file or folder to the game's `saves.extra_paths`, matching only itself (`*`, `?` and `[` in its names bracketed) and written against the game's folders as `PATCH /v1/games/{id}/config` writes them; with `"matching": "<name pattern>"` (such as `*.rvdata2`, one path component, kept as a pattern) only the folder's files whose names match it; `{"remove": "<pattern>"}` takes one out as it's listed (a location's `pattern`), clearing the game's own value when none are left. The list is changed where it's stored, so edits made one after another from several clients all land. `{extra_paths}`, the game's list now; `400 invalid_body` without exactly one of the two, or `404 game_not_found`. Publishes `game.updated`.

### `PATCH /v1/games/{id}/saves/{snapshot}`
`{"pinned": true | false}` pins a backup, so it's kept however many newer ones are taken and doesn't count toward `saves.keep`, or unpins it. `{}`, `400 invalid_body`, or `404 snapshot_not_found`. Publishes `game.saves_changed`.

### `DELETE /v1/games/{id}/saves/{snapshot}`
Deletes one backup, pinned or not, also while the game runs. `{}`, or `404 snapshot_not_found`. Publishes `game.saves_changed`.

#### Cloud saves

GOG and Epic games' saves are synced with the store's cloud by Mira itself, as Galaxy and the Epic launcher do. Where they go comes from the store (GOG's remote config for the game's client, which can name several locations; Epic's cloud save folder from `legendary info`), cached in `cache.db` for a week and read by the same resolver as the list's locations, so they land in the game's own prefix; their folders are backed up with the rest of its saves. A location Mira can't place (a placeholder it doesn't know, a wildcard) makes the sync fail with `cloud_unsupported` rather than guess. GOG keeps cloud saves only for its Windows games here.

Mira decides each location's direction from what it recorded when they were last in sync (`mira.db`, kept on a plain removal, dropped with `delete_metadata`): the local files' paths, sizes and modified times then, and the cloud's newest time then (GOG's listing; Epic's newest upload). Local changed and the cloud not: upload; the cloud changed and local not: download; both: a conflict, and nothing moves until one side is picked. On a first sync, an empty side takes the other's; when both have saves, GOG's checksums or (for Epic, which gives none) newest times within a minute of each other count as in sync, and anything else is a conflict. Only then is gogdl or legendary run, always with a forced direction and Mira's folder (`--save-path`), so neither tool's own decision is used; gogdl's "failed" log lines after an exit 0 count as a failure. Before anything local is overwritten, a `before_cloud_download` backup is taken.

Saves are synced before each launch (see [launch](#post-v1gamesidlaunch)) and again after play, on the saves lane after the after-play backup. A conflict found after play (the cloud changed on another computer meanwhile) overwrites neither side and publishes a persistent `notification` with the error's `code`, `hint` and `fix`. Each sync publishes `game.saves_activity {id, doing: "syncing"}` as it starts, then `game.saves_changed` and `game.saves_activity` with `doing` empty when it ends; after play, the backup and the sync are one stretch of work.

`cloud` in `GET /v1/games/{id}/saves` is null for a game whose store has no cloud saves Mira syncs, else `{store, state, synced_at, checked_at, local_at, cloud_at, files, bytes, locations: [{name, path, state}], reason?}`, from what's stored and the disk, never the network. `state` is `synced`, `local_newer`, `cloud_newer`, `conflict`, `unknown` (not checked yet), `unsupported` (with `reason`) or `off` (`saves.enabled` or `saves.cloud` is off for the game); the whole game's is its most pressing location's. A location found in sync or behind the cloud at its last check reads `local_newer` or `conflict` once its files changed since. `local_at` is this computer's newest save file, `cloud_at` the cloud's newest upload at the last check, and `files` and `bytes` what this computer holds in the cloud's locations, so a conflict can say what each side has. Times are unix seconds, 0 for never or none.

### `POST /v1/games/{id}/saves/cloud`
`{"action": "check" | "sync" | "download" | "upload"}`, whatever `saves.cloud` says. `check` compares and stores the states; `sync` also moves each location the way it's behind, failing with `saves_conflict` (with a `fix` to the game's saves and nothing moved) when one changed on both sides; `download` and `upload` replace one side with the other, for picking a side of a conflict (a side with no saves is left as it is). A [job](#jobs) (kind `saves`, target the game) whose result is `{state, locations: [{name, path, state, moved?}]}`, `moved` being `download` or `upload`. `409 cloud_unsupported` for a game of another store; the job fails with `cloud_unsupported` when the store keeps none for the game, `not_authenticated` (fix: sign in), `cloud_sync_failed`, `gog_api_error`, `game_running` or `game_busy`. Publishes `game.saves_changed`. The game's GOG client secret and tokens never appear in a reply, event or log.


### Your own remote
Saves of games no store's cloud keeps can be synced with storage of the user's own (OneDrive, Dropbox, WebDAV, SFTP or S3), moved by rclone (1.76 or newer, which Mira downloads). Connections are always encrypted: `https://` only, the server's certificate or SSH key checked, and a redirect to `http://` refused. Files are kept as they are, so they can be recovered without Mira. Two remotes can be connected: `primary`, which saves sync with, and `mirror`, which is only ever written to, after each sync.

A game's saves are `<folder>/mira-saves/v1/<key>/<revision>/`, each revision a full copy (`files/<root>/<path>`) with a `manifest.json` written last, naming the revisions it's built on. `key` is the store's id for the game, its save list entry, or its name, or `saves.remote_key`. A revision no other is built on is current; more than one is a conflict. `saves.remote_keep` revisions are kept. Two games with one key here: the second fails with `remote_key_taken`.

Saves sync before each launch and after play as [cloud saves](#cloud-saves) do, with the same timeout, `saves` choices, `saves_conflict` and `game.saves_activity`. What changed is decided from the revision last in sync: one side changed moves that way, both is a conflict unless the files are the same. All local saves gone, or a game matched only by its name meeting saves for the first time, is asked about too. Each revision's manifest is kept beside the game's backups once read (a revision never changes), so a sync lists the game's folder on the remote once and fetches only manifests it hasn't seen. A download is checked against its checksums, refused (`remote_unsafe`) when a file isn't in one of the game's save locations, backed up first (`before_cloud_download`), and finished at the next sync when it was cut short. Only games with `saves.enabled` and `saves.remote` on sync (`state` `off` otherwise), and only once Mira knows a folder their saves go in (from the save locations list, `saves.extra_paths` or a store): until then nothing syncs, `cloud` is null and `POST /v1/games/{id}/saves/cloud` is `409 cloud_unsupported`. An upload that fails is owed: it's tried again at startup, every 15 minutes and at the game's next launch. The first failure of an outage publishes a `quiet` notification; a second, ordinary one follows once uploads have failed for a day. Saves over `saves.max_mb` fail with `saves_too_large` and aren't owed: they're tried again only after the game is played next. Once an upload's saves are copied aside, the game is free again (`doing` turns `uploading`): it can be launched, moved or synced meanwhile, though another sync of the same game waits for the upload to end.

`cloud` in `GET /v1/games/{id}/saves` then has `kind` `remote`, `store` (the remote's name), and besides the usual fields `device` (whose the remote's newest saves are), `key`, `pending` and `error` (the last failure's code). `POST /v1/games/{id}/saves/cloud` takes the same actions; its result is `{state, revision, moved?, other?, leaves?}`, `other` being the remote's newest saves `{device, at, files, bytes}`. When devices saved apart, `leaves` lists each one's newest `[{id, device, at}]` and `saves_conflict` names them; a `download` with `"leaf": "<id>"` takes that one (`saves_not_found` once it's gone). Errors: `remote_offline`, `remote_sign_in`, `remote_full`, `remote_certificate`, `remote_host_key`, `remote_insecure`, `remote_damaged`, `remote_unsafe`, `remote_unsyncable`, `remote_key_taken`, `saves_unplaceable`, `saves_too_large`, `rclone_missing` and `remote_failed`.

Sign-ins are in `rclone.conf` in Mira's config folder, readable only by the user; none is in a reply, event or log.

### `GET /v1/saves/remote`
`{primary, mirror, rclone: {installed, path}, synced_at, pending: [{id, name, slot, state, error}]}`. A remote is `{provider, name, folder}` or null; `pending` are the games owed an upload, in conflict or too large to sync (`error` `saves_too_large`), without locked hidden ones.

### `PUT /v1/saves/remote/{primary|mirror}`
`{"provider", "name", "folder"?, "ca_file"?, "host_keys"?, "values"?}`. `values` are `url`, `user` and `password` for `webdav`; `host`, `port`, `user`, `password` or `key_file` for `sftp`, which also needs the `host_keys` the user trusted; `endpoint`, `region`, `access_key_id` and `secret_access_key` for `s3`, whose `folder` starts with the bucket; none for `onedrive` and `dropbox`, which are signed in to in a browser. `ca_file` is a certificate to trust besides the system's. A `folder` ending in `mira-saves` (any case) is stored without that part, since Mira makes its `mira-saves` folder inside it (an S3 bucket stays). A [job](#jobs) (kind `saves`) that writes and deletes a small file before storing anything, so a remote that fails replaces nothing; its result is the `GET`'s. A browser sign-in's address comes as `saves.remote_sign_in {slot, url}` and in the job's progress, and is waited for 5 minutes. Fails with `invalid_remote` or the errors above; `409 remote_none` for a mirror without a primary. Publishes `saves.remote_changed`.

### `DELETE /v1/saves/remote/{primary|mirror}`
Forgets the sign-in and the games' sync state, and for the primary the mirror's too. Nothing on the remote or this computer is deleted. Publishes `saves.remote_changed`.

### `POST /v1/saves/remote/{primary|mirror}/test`
A job that writes and deletes a small file there.

### `POST /v1/saves/remote/sync`
A job that syncs every game, whose result is `{synced, failed: [{id, code}]}`.

### `POST /v1/saves/remote/host-keys`
`{"host", "port"?}`. A job whose result is `{host_keys, fingerprints}`: the SSH server's keys now, for the user to compare and `PUT` to trust. Needs OpenSSH (package feature `ssh`).

### `POST /v1/saves/remote/ssh-key`
`{path, public}`: the SSH key Mira makes for remotes, made on first use.

### `GET /v1/saves/manifest`
`{url, games, fetched_at, checked_at}`: the list's address, how many games the index holds (0 before the first download, or after `saves.manifest_url` changed until it's fetched from there), when it was last downloaded and when last checked (unix seconds, 0 for never).

### `POST /v1/saves/manifest/update`
Checks for a newer list now. A job (kind `saves`, target `saves-manifest`) whose result is `{changed, games}`, publishing `saves.manifest_changed` when `changed`; while one runs, answers with its id. A list that doesn't parse fails with `manifest_invalid` and the index stays as it was; reads go on answering from the old index while a new one is built.

### `GET /v1/saves/entries?q=`
`{entries: [{name, alias_of?}]}`: up to 50 entries whose name contains `q`, names starting with it first, then shorter names first. `alias_of` is the entry an alias leads to. Starts a fetch when the list is due, answering from the index there is meanwhile (empty before the first download).

## Events

### `GET /v1/events`
Server-Sent Events:

```
id: 42
event: game.updated
data: {"id":"celeste","name":"Celeste", ...}
```

A new connection (no `Last-Event-ID`) first gets the buffered events replayed, then a `stream.live` event with no id: everything after it is new. Show replayed events as state, and announce only what arrives after `stream.live`. Reconnect with `Last-Event-ID` to replay what was missed; a resumed connection gets no `stream.live`. The buffer holds the last 500 events in memory. A client that falls further behind than that, or resumes from an id the buffer no longer holds, gets a `stream.gap {"missed": n}` event with no id just before the next event it can have, and should list what it shows again. Ids start from the clock, so they keep increasing across a daemon restart. Each stream holds one of mirad's request threads, so at most 16 are open at once; another gets `503 too_many_streams`.

| Event | Payload |
|---|---|
| `game.added` | The game, plus, for a scanned folder, `auto_install`: whether the scan runs its installer on its own. |
| `game.updated` | The game. |
| `games.updated` | `{games}`: every game a `PATCH /v1/games` changed. A client open across a restart asks for every game again on reconnecting. |
| `library.changed` | `{}`: every record may now say something else; refetch `GET /v1/games`. |
| `game.removed` | `{id}`. |
| `games.removed` | `{ids}`, from `POST /v1/games/delete`, a store import that found games uninstalled, or Steam finishing an uninstall Mira handed it. |
| `removed_games.forgotten` | `{ids}`, from [`POST /v1/removed-games/forget`](#post-v1removed-gamesforget), once they've left the removed games. |
| `sources.changed` | `{source, ready?}`: what `GET /v1/sources` lists for `source` changed (empty when it's the whole list: its order, hidden mode's own list) (added, taken off, imported, its sidebar or library flags). `ready: true` when it may also have been signed in or out, installed or removed, so a client asks its account or install again; otherwise the list alone says what changed. |
| `config.changed` | `{keys, values, frontend}` after `PATCH /v1/config`, a reset, or a hand edit of `settings.toml`: the dotted settings keys that changed, with `frontend` among them when the `frontend` table did; `values`, each changed key's new value except a secret's; and the whole `frontend` table, so a client applies a change made elsewhere without asking again. `keys` is never empty: a client reacts only to the keys it shows. A change to `frontend` alone (a window's size, zoom or sort saved) changes nothing in mirad. |
| `game.state` | The game plus `state` (`running`, `exited`, `crashed`, `idle`) and, after an exit, `exit_code`, `signal`, `played_seconds` and `error`. `crashed` means a crash signal (or a shell's 128 + one), exit code 126/127 or a program Wine couldn't load, or Wine's "Unhandled ..." report in the log followed by a non-zero exit, or a non-zero exit whose log names a known cause (a missing DLL or .NET, Vulkan failing to start, an anti-cheat error); a plain non-zero exit is `exited`, and so is anything after a stop. A crash adds `code` (`crashed`, `killed` or `start_failed`), a plain-language `error` that is also the game's `last_error`, a `hint` and a `fix` that opens the game's log, or for a missing DLL a winetricks verb installs, `"step": "winetricks:<verb>"`. |
| `game.programs_found` | `{id, by, programs: [{name, exe}]}`, after a program run in the game's prefix (`by`, its file name) exits having installed these. `exe` is ready for a launch option's, as `{prefix}/...` inside the prefix. |
| `game.installer_leftover` | `{id, installer_dir, bytes}`, after an install or `confirm` left the game somewhere other than its installer's folder, which is still on disk inside a library root (never a disc or a folder outside them). Delete it with `DELETE /v1/games/{id}/installer`. |
| `game.launched` | `{id, via, tracked}` for launches handed to Steam or a store launcher. |
| `game.install.*` | See `POST /v1/games/{id}/install`. |
| `game.metadata_ready`, `game.metadata_failed` | See metadata refresh. |
| `game.artwork_*` | See the artwork endpoints. |
| `game.achievements_ready` | `{id, total, unlocked}` after an [achievements](#achievements) refresh changed the list to a non-empty one. |
| `saves.remote_changed` | `{}` when a save remote was connected or disconnected. |
| `saves.remote_sign_in` | `{slot, url}` when connecting a save remote needs a browser sign-in, at rclone's page on this computer. |
| `game.saves_changed` | `{id}` when a game's [save](#saves) backups or cloud state changed, or a backup after play failed or succeeded again. |
| `saves.manifest_changed` | No payload: a newer save locations list is in use, so any game's `GET /v1/games/{id}/saves` may answer differently. |
| `tricks.*` | See `POST /v1/games/{id}/tricks`. |
| `library.install.*` | `{source, ref, update}`; `progress` adds `progress`, `eta` and `bps`. |
| `library.artwork_ready`, `library.artwork_failed` | `{source, ref}`, plus the error fields on failure. |
| `library.catalog_checking`, `library.catalog_checked` | `{source}` while `GET /v1/library` re-checks a store's owned titles; `checked` adds `changed`, and a check that failed adds the error's `code`, `error`, `hint` and `fix` (the stored list stays). |
| `library.hidden_changed` | `{source, refs, hidden}` after `POST /v1/library/hidden`. |
| `hidden.changed` | `{password, locked}` when the [hidden games](#hidden-games) password is set or removed, or they lock or unlock. |
| `concealed` | No payload: a buffered event about a hidden game, blanked when hidden games locked. |
| `job.started`, `job.progress`, `job.finished`, `job.failed` | See [Jobs](#jobs). |
| `runners.download.*`, `runners.updated`, `runners.removed` | See the runner endpoints. |
| `umu.setup.*`, `winetricks.setup.*`, `rclone.setup.*` | Tool installs. |
| `launcher.install.*` | See `POST /v1/launchers/{id}/install`. |
| `game.saves_activity` | `{id, doing}` when what's being done with a game's saves changes: `backing_up`, `restoring` or `syncing` as it starts, `uploading` once a remote sync's saves are copied aside and sent, empty when it's done (as `doing` in `GET /v1/games/{id}/saves`). |
| `notification` | A message for the user, with its level. `persistent: true` marks one that should stay until dismissed, `quiet: true` one a client lists rather than pops up; a game's carries its `id`, and one from an error carries `code`, `error`, `hint` and `fix`. |

`mira watch` in `src/cli/main.cpp` is a minimal client.
