# The backend (`mirad`)

Mira is a Linux game launcher for native games and Windows games run through Wine or Proton. It is three programs:

| Program    | Role |
|------------|------|
| `mirad`    | The daemon. Owns all state and does all the work. |
| `mira`     | Command-line client. |
| `mira-gui` | Qt frontend. |

The only link between them is the REST API in [`api.md`](api.md), served over a Unix socket. `mira-gui` does not link against `mira_core` and never reads `settings.toml` or the library database itself. If the frontend needs something the API doesn't offer, add an endpoint.

Every endpoint gets a matching `mira` command, so anything the GUI can do can also be done from a terminal.

## Code layout

```
src/
  core/       Result<T>, Command (argv + env + cwd), Paths (XDG), Strings, Log, BackgroundQueue, TOML/JSON helpers
  config/     Schema (every setting declared once), Config (settings.toml and frontend.toml),
              Resolver (default -> file -> per-game lookup), KnownExePatterns and RunnerSources (plain data)
  model/      Game, RunnerBuild, Event, Candidate: plain structs with ToJson/FromJson
  store/      GameStore and MetadataStore, over SQLite (mira.db, cache.db)
  library/    Detector, Scanner, AutoSetup, AutoInstall, Watcher, ArchiveExtractor, WinePrefix,
              PrefixNaming, Relocate, FolderTags, ILibrarySource, SourceRegistry, Catalog, SourceRemoval
  runner/     IRunner with Native, Proton, Wine and Steam runners, RunnerRegistry, Downloader,
              Exec, GameMode, Winetricks
  proc/       ProcessSupervisor, Session, ExitReason, Stats, ProcessIndex
  stream/     SunshineApps: the server side of streaming, this computer's games in Sunshine's app list
  desktop/    DesktopEntries (menu entries for games) and DesktopEntryScanner (import existing entries)
  steam/      Vdf parser, SteamDetector, SteamScanner, SteamSource, SteamWebApi, FriendsStatus,
              Achievements (Steam's stats files), GridArt (picks into Steam's library)
  epic/       Legendary wrapper, importer, installer, source, achievements and the EOS overlay (library/Stores.cpp lists the five stores)
  gog/        gogdl wrapper, importer, installer, source, achievements (GOG Galaxy's gameplay API) and comet
  itch/       butlerd JSON-RPC client, importer, installer and source
  amazon/     Nile wrapper, importer and source
  humble/     humble-cli wrapper (downloads only, not an ILibrarySource)
  launchers/  Battle.net, Ubisoft Connect, EA app, Microsoft 365 and Creative Cloud, each installed into its own prefix
  emulators/  The emulator table (install route, ROM extensions, firmware, launch args) and the ROM folder importer
  modmanagers/  Vortex and Mod Organizer 2: download, adding to a game, and Purge (undoing a manager's deployment and deleting its data for one game)
  lutris/     Lutris library import
  heroic/     Heroic Games Launcher import
  metadata/   Cover art and store metadata fetching
  achievements/  Achievement lists from each store, the system locale, and achievement icons
  saves/      The save locations list (download, index, matching a game to an entry), resolving a game's save files, and their backups
  setup/      `mira setup`: wrapper script, desktop entry and icon for the AppImage
  system/     Packages: the distro packages each feature needs, and the command that installs them
  updates/    What has a newer version: Mira, runners, store tools and emulators
  voice/      Voice typing: whisper.cpp's server and models Mira downloads and runs, or the user's own server
  api/        EventBus (in-memory pub/sub), Jobs, Services and Server; routes/ holds the REST routes by area
  cli/        `mira`
  wrapper/    `mira-run`, the process that owns a launched game's session
  mirad_main.cpp

frontend/     mira-gui, see frontend.md
tests/        doctest unit tests (mira_tests)
packaging/    desktop entry, icons, PKGBUILD
cmake/        AppImage build
```

Route files register through a `Router`, which runs every handler behind one gate that sees the parsed body (httplib's pre-routing handler runs before the body is read). While hidden games are locked, the gate answers a request naming one as a missing game; list routes skip them through `Services::Conceals`, and `EventBus`'s filter drops or rewrites events about them.

HTTP goes through `net::Fetch` (libcurl). A GET with `cache_for` set (Mira's release list, runner release lists) is also kept under `$XDG_CACHE_HOME/mira/http`: answers under 2 MB, the folder trimmed to 8 MB and 30 days, never for requests with an Authorization header. An answer younger than `cache_for` is returned without a request, an older one is revalidated with its ETag/Last-Modified, and a failed request returns the stored answer. The umu and anti-cheat lists are files, so they are asked about with If-Modified-Since from the file's mtime instead.

## Storage

All user state lives in `$XDG_CONFIG_HOME/mira` (normally `~/.config/mira`):

```
settings.toml   backend settings, validated against config/Schema.cpp
mira.db         the library (SQLite; mira.db.bak is a copy from the last start)
cache.db        fetched store info and which artwork/ file is each art slot's (SQLite)
artwork/        downloaded art, artwork/<id>/<slot>.*
frontend.toml   GUI settings, stored and returned verbatim by the backend
logs/           per-game output from the last launches, and mirad.log (mirad's own, the previous run's as mirad.log.1)
```

`settings.toml` is TOML so people can edit it, also while mirad runs: a saved edit applies at once (`Services::SettingsChanged`, which a request's change goes through too), and an app change re-reads the file first so it only changes its own keys. An edit that doesn't parse changes nothing and sends a notification naming the line. At startup such a file is renamed to `.bad`, and mirad goes back to the last settings that loaded (kept in `mira.db`), or to defaults. The file holds only the values that were set (`Config::set_`; the defaults with those over them are what's read), under a header line saying so; a value is removed by a reset or a `null` in a patch, and tables left empty go with it. Older versions wrote every default out, so a file without the header is cleaned once on load: values equal to today's default or to one the schema entry lists as earlier (`Entry::old_defaults`) are dropped, and the file as it was is kept as `settings.toml.with-defaults.<date-time>`. The library and prefix folders list no earlier defaults, since games live in the folders an install started with. A changed default gets its old value added to `old_defaults`, for files still to be cleaned. Every load also drops what no setting reads (settings since removed, the old `[frontend]` table), naming them in the log and keeping the file as it was as `settings.toml.with-removed-settings.<date-time>`; a value of the wrong kind goes back to its default the same way, kept as `settings.toml.with-invalid-settings.<date-time>`. Each copy is stamped so a later release's cleaning never replaces an earlier one; a migration of a setting that moved elsewhere reads `Config::FileAsLoaded`, the values before that. `GET /v1/config` sends a secret (`Entry::is_secret`) as `""` and lists the set ones in `secrets_set`, unless asked with `?reveal=1`.

**mira.db** (`store::GameStore`): `games` (JSON text for `runner_config`, `overrides`, `env`, `candidates`), `game_tags` (removed with their game), `sessions` (kept when their game is removed, so a game added again under its id gets its play history back; `mira-run` writes a session's row through its own connection, and mirad marks it counted), `store_installs` (a store game Mira downloaded itself rather than through the store's tool, an itch.io game hosted on another site: which builds it came from and the file it got, dropped with the game), `removed_games` (what the user set on each removed game, as JSON, which `Reattach` puts back on a game added under its id; `NextId` gives a game found at a removed one's `install_path` that id), `settings_snapshot`, `ui_state` (the GUI's window state, kept out of `frontend.toml`), and `hidden_titles` (store titles hidden while not installed; a hidden title's game takes the `hidden` tag as it's added, and a removed hidden store game puts its title back), `secrets` (values clients can't read through settings.toml: the hidden games' password hash), and `cloud_sync` (each cloud save location's state at its last check and sync; kept on a plain removal, dropped with `delete_metadata`). Each change is a transaction, then updates an in-memory copy that answers reads. Each start runs `PRAGMA quick_check` and writes `mira.db.bak`; a damaged file is renamed to `.bad` and the backup used.

**cache.db** (`store::MetadataStore`): fetched info per id, games and store titles alike, plus `artwork` rows pointing at each slot's file under `artwork/<id>/`, `lists` of what's fetched for the whole library (Steam's tag names), `achievements` per game (icons under `artwork/<id>/achievements/`, dropped with the game's metadata), and `cloud_saves`, where each GOG or Epic game keeps its cloud saves, dropped likewise. `save_entries` and `save_ids` index the save locations list: a rebuild writes the next generation of rows in batches beside the current one, switches the `lists` row `save_entries` to it and only then deletes the old rows, so reads never wait out a rebuild or see half of one. Everything in it can be fetched again, so a damaged one is started over.

Only mirad opens either database. Schema changes are steps appended to `kMigrations`, counted by `PRAGMA user_version`; never edit a shipped step.

Each release upgrades directly from `MIRA_UPGRADES_FROM` in CMakeLists.txt onward, and says so in its notes; an update goes to the newest release that takes the installed version, and the restarted Mira goes on from there by itself. Code that carries old data over (`src/migrate/`, or marked `Temporary:`) stays about three minor versions after the first release with it, and the PR that deletes it raises `MIRA_UPGRADES_FROM` to that release (CI checks). Schema steps stay for good.

## Running the daemon

`mirad` never daemonizes itself, and users don't run it:

1. **Started by the GUI.** `frontend/app/DaemonSupervisor` probes `GET /v1/health`. If nothing answers, it starts `mirad` from next to its own binary or from `PATH` and stops it again on quit. One that answers from another build (its `version` and `commit` differ from the GUI's, as after an update, a reinstall or a crashed GUI) is stopped with `POST /v1/shutdown` and replaced; games keep running and the new one adopts them. A daemon of this build it didn't start is left alone. If mirad goes away while the GUI runs (the event stream drops), the GUI starts it again and says so, up to three times in five minutes; games keep running and are adopted, and store installs and downloads go on. Closing the window hides Mira to the tray, so `mirad` keeps running; quitting while installs run asks first. `mira-gui` holds a `QLockFile` at `$XDG_RUNTIME_DIR/mira/mira-gui.lock` so a second launch exits instead of opening another window.
2. **Started for `mira`.** A `mira` command that finds nothing listening runs `mira-gui --hidden` (in the tray, or minimized with no tray) on a desktop, or `mirad` for the length of the command without one. A game menu entry runs `mira launch`, so it works with Mira closed.

Playtime doesn't depend on either staying up: `mira-run` writes each session's record itself.

`packaging/mira.desktop` launches `mira-gui`. There is no menu entry for `mirad`.

## Idle cost

The daemon should cost nothing when idle:

- `EventBus::WaitNext` waits on a condition variable. The 20-second timeout only runs while an SSE client is connected, to notice when it goes away.
- Shutdown uses `sigwait`, not a polled flag. Stopping wakes every background wait at once (open event streams, the external-game watcher, the per-game exit watchers), so quitting never waits out a poll interval.
- Background work runs on `Lane`s (`src/core/Lane.h`): named pools whose threads start when work arrives and exit after 30 idle seconds, so an idle mirad keeps only a handful of threads.
- `butlerd` (itch.io) stops after five quiet minutes and starts again on the next call.
- whisper.cpp's server, for voice typing managed by Mira, starts for the first recording and stops after ten quiet minutes, since it holds its model in memory. Its watcher thread sleeps until a server starts.
- The external-game watcher scans `/proc` every 3 seconds while there are Steam or store-launcher games to look for, and every 15 otherwise. It rebuilds that list only when `GameStore::Revision()` or `Config::Revision()` changes.
- `library::Watcher` blocks in `epoll_wait` on inotify, an eventfd and a timerfd. The timer is armed only while a new folder is still growing, to wait until a copy finishes, or while Steam is still writing an app manifest. There is one non-recursive watch per library root and per sorting folder in it, and one per Steam library's `steamapps`, whose manifest writes start a Steam import (`Services::ScanSteamLater`) once they stop for 3 seconds.

## Detection and scanning

`library::Detector` scores the executables in one game folder using the `detect.*` settings (the scores themselves are in `library/ProgramScore`). Each rule in `detect.rules` is a plain function, and removing a rule from the list disables it: `deny_patterns` (helpers and installers by `detect.*_patterns`), `name_similarity` (the program's name against the game's, ignoring build words such as `Win64-Shipping` and knowing initials and Roman numerals), `engine` (the files Unity, Unreal, Godot, Ren'Py and others keep beside a game's program), `helpers` (words and folders that say it's something else, unless the game's own name has them), `depth` (an engine's `Binaries/Win64` and the like aren't counted), `size`, `build` (native over Windows, 64-bit over 32-bit, a starter script over its binary, and never an `.exe` over the native program of its name beside it), `shallowest`, `program_info` (the product name in a Windows program, and console programs; the 8 likeliest are read) `starters` (a script that runs a program at or below its folder by name, as `./game` or `bin/game`, ranks just above it, since it sets the libraries, working folder and Wine variables the game expects) and `known_programs` (the program the save-location list's `launch` names for a game of that name or folder, when it's really there and isn't a launcher or tool; kept with its save locations in `cache.db`'s `save_entries`, and a first scan waits for that list once its download starts, which it gives 2 s). An archive's listing is scored the same way, without `program_info`. Windows candidates are `.exe` and `.msi` files; Wine runs an `.msi` through `msiexec` and a `.bat` or `.cmd` through `cmd`. An installer is told by its name only (`detect.installer_name_patterns`, or an `.msi`), as a first guess the user can change on the setup card; uninstallers (`unins*`, `uninst*`) never count. Nothing in a redistributables folder, a hidden folder or one starting with `_` is offered, nor hidden files or shared libraries. Every game found is stored `not_set_up` until the user confirms it, waiting on `install` when its best candidate is an installer. The default deny and installer patterns live in `src/config/KnownExePatterns.h`.

`library::Scanner` treats each folder directly under a library root as one game. A folder already known by `install_path` is never detected again, so a scan never overwrites a user's changes. `prefix_root` and anything that looks like a Wine prefix are skipped. Folders that disappear are marked `missing`, or removed when `library.remove_missing` is on, unless the root lists empty (an unplugged drive). A root that can't be listed (permissions, a stale network mount) skips that step, so it never looks empty.

In a root listed in `tags.sorted_roots`, games are sorted into `.hidden` and a folder per tag in `tags.folders` (`library/FolderTags`): a game goes in its first tag in that list's order, or the one picked for it (`Game::folder_tag`). The scan lists those folders' games as well, and tags a new game by where it was found. Before adding a new folder it tries to match it to a known game whose folder is gone (its executable is inside), and follows that game instead, rewriting its tags to the new place; when several games fit, `library::UnclearMoves` (owned by `Services`, filled by every scanner) holds the folder until a client settles it. A game installed inside its prefix is sorted by a link (`Game::library_link`), which scans and the watcher never follow; any other link to a folder is scanned as before. `library::SortRules` is the settings sorting reads, so the preview endpoint can try folder tags that aren't saved. Going the other way, `Services::SortByTags` renames a game's folder to where its tags put it after a tag change, a settings change, the game's exit or mirad's start. Both ways prune the sorting folders left without games. Folders and tags stay one state: there's no sync step, since a rename within a drive is instant. A game's Steam tags are fetched with its metadata (`metadata::FetchSteamTags` for the library at once) and kept in its metadata record, never on the game; `GET /v1/tags` (`api/routes/TagsRoutes`) offers them beside the library's own tags.

`library::AutoSetup` stores a new game and publishes `game.added` before any provisioning. Native games are stored `ready`, Windows games `setting_up`.

`library::Watcher` runs `Scanner::ScanRoot` when a root changes. A new folder is scanned once its size stops changing for `scan.delay_s`. A deletion is scanned right away.

## Runners

`runner::IRunner` has `kind()`, `Discover(config)`, `Provision(game, build)` and `BuildCommand(game, build)`. There are six runners:

- `NativeRunner` runs the executable directly.
- `ProtonRunner` runs Proton builds through `umu-run`. It uses the `umu-run` on `PATH`, or Mira's own copy under the tools folder.
- `WineRunner` runs the system Wine or any Wine build it finds.
- `SteamRunner` runs a Steam game with the Proton build and prefix Steam already set up for it, or in that prefix with the Proton build picked for the game (`steam.proton`, resolved by the launch and passed as its build).
- `EmulatorRunner` runs a ROM in its source's emulator, with that emulator's launch args.
- `BrowserRunner` runs an HTML game (platform `web`). Its builds are the browsers on `PATH` and those installed from Flathub (found where Flatpak keeps apps, `$FLATPAK_USER_DIR` and `$FLATPAK_SYSTEM_DIR` or their defaults), Chromium's family first, since it opens a page as an app window. A Flatpak runs as `flatpak run --filesystem=<profile> <app id>`. `flatpak run` moves itself into a scope of its own (`app-flatpak-<id>-<instance>.scope`), out of `mira-run`'s group, so `ProcessSupervisor::Stop` also signals the Flatpak scopes that the game's own processes moved into; the user's own copy of the browser is another instance with its own scope and is never touched. The command is `mira-run --serve <game folder> --port N -- <browser>`: `mira-run` serves the folder on `127.0.0.1` (with the cross-origin headers Godot's web exports need for SharedArrayBuffer) for as long as the browser runs, so the game's session ends when its window closes. The browser gets a profile of its own under the game's `data_dir` (`browser/<name>`), so it never joins a browser that's already open. The port comes from the game's id, the same on every launch and computer, because a browser files a page's saves under its address; another program holding it is `web_port_busy` rather than a move to another port, which would hide the saves. No browser installed is `RequireFeature("browser")`'s error, which offers installing Chromium; on an image-based system (Bazzite, Silverblue, SteamOS), whose packages aren't meant to change, it's `missing_browser` with a link to Chromium on Flathub instead. With only Firefox's family installed, a launch is `chromium_suggested`, offering the `chromium` feature, until `runners.browser_firefox` is on.

The scan takes a folder for an HTML game only when nothing in it runs: an `.html` page at its top, or an `index.html` one folder down, that has a script or a canvas, and isn't a redirect, a link to a site or one of a game's documents by name (a readme, credits, a walkthrough).

Neither `umu-run` nor `wineboot` gives a reliable exit code for prefix creation, so both runners check that `drive_c` exists afterwards.

`RunnerRegistry` turns a `kind:name` reference into a runner and build. `latest` picks the newest build. `auto` (the default for `default_runner.windows`) prefers a distro-packaged build, then GE-Proton or Wine staging-tkg, then the newest, and uses Proton when any Proton build is installed. Provisioning pins the resolved build onto a game whose `runner_ref` is set, so installing another build never changes a working game; a game on the default (empty `runner_ref`) keeps following it. A pinned build that's gone (removed after a newer one of its line came) resolves to the newest installed build whose name differs from it only in its numbers, so `GE-Proton11-7` runs on `GE-Proton11-9` (`RunnerRegistry::StandIn`). Updating a build through Mira (`POST /v1/runners/update`) moves every reference to it onto the new one: games' `runner_ref`, their overrides and every runner setting (`runner::RepointRefs`). A build removed any other way (`DELETE /v1/runners/...`, by hand, or before that existed) is moved off the same way by `runner::RepointRemovedBuilds`: at startup, after a removal, and when a launch has to use a stand-in, so a game shows the build it runs. Runner settings left at their default aren't moved: they keep following the default.

Windows games are provisioned when they are detected and again on later scans while they are still `setting_up`. A game that broke because no runner was available is provisioned again on each scan, when a runner download finishes, and when it is launched.

`runner::Downloader` lists and installs Proton and Wine builds from GitHub releases (sources in `src/config/RunnerSources.h`) and checks their checksums when the release has them.

## Launching

A direct launch goes through `mira-run` (`src/wrapper/main.cpp`). `mirad` resolves the runner, applies `command_wrappers` and `launch.env`, and passes the command to `mira-run`. It waits only for a short status handshake over a pipe.

`mira-run` owns the session: `launch.pre_script`, the game process, `launch.post_script`, the game's output in `logs/<id>.log`, and a session record in `mira.db` written before and after. The session completes even if `mirad` dies in the meantime. `launch.gamemode` registers every process in the game's cgroup with GameMode over D-Bus through `gdbus` (one there at the start at once, a later one once it has lived through a 1 s scan) and unregisters each as it leaves, so a game that hands off to a new process stays registered. Without libgamemode preloaded, `gamemodelist` doesn't show these; `gamemoded -s <pid>` does.

`launch.pre_steps` and `launch.post_steps` never reach `mira-run` as their own thing: `library::ResolveLaunchScripts` (`src/library/ScriptPresets.cpp`) folds the chosen steps into the two scripts, each in a subshell guarded by `|| true` after the game's own script. So a post-exit step runs wherever the post-exit script runs (mira-run, or `ProcessSupervisor` for a tracked Steam or launcher game). The tables' commands fill in `{steam}` (`steam::SteamCommand`), `{steam_pid}` and `{runtime}` (the socket's folder, where the power profile to go back to is kept) at launch. `library::OwnScript` turns a script that is a file's path into a command that runs it.

A store source can add to a launch through `ILibrarySource::BeforeLaunch`, which returns `LaunchExtras`: arguments, environment, argument prefixes `mira-run` masks in its log (`--redact`), and files `mirad` deletes when the game exits. Epic uses it for its sign-in arguments. A failure there is logged and the game starts without them. Before a Windows Epic game starts, Epic also points its prefix's `user.reg` at the EOS overlay (`HKCU\Software\Epic Games\EOS`, `OverlayPath`), as `legendary eos-overlay enable --prefix` does, while `epic.eos_overlay` is on for it, and drops that while it's off (`src/epic/EosOverlay.cpp`). An EOS game asks there, on its first sign-in, whether it may use the account; without the overlay it waits at its sign-in for good (Bloons TD 6). A prefix whose Wine is running writes its registry back without the change when it stops, so the next launch sets it again. `LaunchExtras::shared` is a program the store's running games share, named by `ILibrarySource::SharedProgram`: GOG's comet (`src/gog/Comet.cpp`). `ProcessSupervisor::StartShared` runs it in a systemd scope named after the program and a hash of the data folder, so a test's or another Mira's never clashes, before the game starts; the exit hook stops it once no game of that store is running, and waits for it to end. A scope left from before mirad restarted is stopped by the next exit of one of its games; comet's `--quit` also ends it once the games that connected have gone.

`mira-run` shares its process group with the game, so `kill(-pid)` stops the whole tree. It ignores SIGTERM and SIGINT so it can still run the post script and write the final record.

`proc::ProcessSupervisor` waits on `mira-run` and reads the finished session record, plus the end of the game's log for Wine's crash report, and `proc::ClassifyExit` decides between a crash and an ordinary exit for every launch path. At startup, `Reconcile()` archives finished sessions, re-adopts any `mira-run` still alive and closes the rest as `incomplete`. A finished session is added to the game's `play_seconds` once: the game remembers the newest session it counted (`last_session_at`).

If `mira-run` can't be found or started, `mirad` launches the game directly with no session record or log.

## Saves

Where a game keeps its saves comes from the save locations list (`src/saves/Manifest.cpp`, indexed in `cache.db`); everything done with them is Mira's own. `saves::FindEntry` picks a game's entry, and `saves::PlanFor` decides whether Mira keeps its saves at all:

| Game | Mira backs up its saves |
|---|---|
| Steam, started by the Steam client, with Steam Cloud in its entry | No, while `saves.skip_cloud` is on: Steam Cloud keeps them |
| Steam started directly, or without Steam Cloud | Yes |
| Anything else with save locations | Yes |
| Only registry saves | No |

Registry saves aren't kept: a game's registry lives in its prefix's `user.reg` with every other program's settings, so putting back an old copy would undo those too.

`saves::Find` (`src/saves/Resolve.cpp`) resolves one location. Placeholders in the list's, GOG's and Epic's forms map to the same folders (`saves::RootsFor`): the prefix's Windows user folder (`library::WindowsUserDir`: `steamuser` once Proton made it, else `$USER`), the install folder, a Steam game's library and Steam's own folder, or the home and XDG folders for a native game. The glob walker matches one path component at a time, ignoring case for a Windows game, follows symlinks only while matching the location's own folders, and never enters `dosdevices`. A location that would take a whole prefix, home or user folder, or one of their shared folders, is refused, also when a symlink leads there (Wine links a prefix's Documents to the home folder's). Each found file is described by a logical root (`install`, `prefix`, `prefix_user`, `steam_library`, `steam`, `home`; the deepest holding it) plus a path inside it, never an absolute path, so a copy taken now still lands right after the game or its prefix moves or its runner changes between Wine and Proton. A list location in Steam's `<root>/userdata/<storeUserId>/<appid>` only means something when Steam runs the game; for a copy started without Steam, `saves::FileLocations` moves it to the Steam emulator such a copy ships with, gbe_fork's `GSE Saves/<appid>` and Goldberg's `Goldberg SteamEmu Saves/<appid>` in `<winAppData>` (`<xdgData>` for a native game), or `Steam/CODEX/<appid>` and `Steam/RUNE/<appid>` in the public Documents, which keep the same files. Only a location naming one app id moves, since the emulator's folder holds every game's.

Backups (`src/saves/Backups.cpp`) live outside every game's folders, in `saves.backup_root` or the default Mira folder's `saves`, so they don't move or go with a game's files; ones made before that place changed are still read from `saves` in any Mira folder (`saves::BackupRoots`); `saves` is one of the Mira-folder names a drop or scan never takes for a game. `saves::TakeSnapshot` writes a snapshot into `<id>.partial` and renames it when complete, so a crash or cancel leaves no half snapshot (the next backup clears the leftover). Files unchanged since the newest snapshot (path, size and mtime) are hard links to its copies, and copies keep their mtimes, which is also how "nothing changed" is decided without reading a byte. Every backup holds the game's launch claim (`Services::BackUpSaves`), so it can't overlap a session, a move, a delete or another backup of the same game. After a session, the exit hook posts the backup to the `saves` lane after `game.state` went out, so exiting isn't slowed; a failure there is kept in the game's `state.json` for the GUI rather than lost in a job nobody watched. A restore (`Services::RestoreSaves`) snapshots what's there first (`before_restore`), checks every file has a folder to go to before writing any, and puts each one in place by copying beside it and renaming over it, so a file is never left half written.

Cloud saves (`src/saves/Cloud.cpp`) go through a `saves::CloudSide` per store (`gog/CloudSaves.cpp`, `epic/CloudSaves.cpp`): where the game's saves go, what the cloud holds, and moving one location one way. `saves::RunCloud` classifies each location itself, from the state it stored in `mira.db`'s `cloud_sync` at the last sync (not re-fetchable, unlike `cache.db`), and only then calls the tool with a forced direction: gogdl calls a conflict a sync, and legendary has no conflicts at all. For GOG, the game's own client id and secret come from its newest build's manifest (zlib JSON, inflated with the `python3` gogdl runs on, since mirad doesn't link zlib) and are cached with the locations in `cache.db`; the listing needs a token for that client, which `gogdl auth --client-id` gets from the account's sign-in, so Mira never handles the refresh token. Nothing a tool prints goes into an error, since gogdl's tracebacks can hold the token URL.

The user's own remote (`src/saves/remote/`) is rclone as transport only: `Rclone` finds, installs and runs it on Mira's own config file with no inherited `RCLONE_*`, `RemoteConfig` and `Connect` check and store a connection, `Revisions` reads and writes revisions and finds the leaves of their parent graph, and `RunRemote` (`RemoteSync.cpp`) decides a game's direction from `mira.db`'s `remote_sync`. There's no shared "latest" file, so two uploads at once are two leaves, a conflict, never one lost. A remote's manifest is untrusted: `Targets` (`Apply.cpp`) takes a file only where one of the game's save locations matches it, through no symlink past the location's literal part. `Apply` journals the revision inside the game's backups before its first write and replaces each file by rename, so `FinishApply` can finish one cut short; `DropApply` gives it up once the game was played, since finishing would overwrite that session. `Services::PullRemoteSaves` compares one listing of the whole remote (`ListGames`) with the manifests already read, so a check with nothing new is a single rclone run. `KeepConflict` downloads a conflict's other side into `.remote-conflict` in the game's backups, and `RunRemote` with `offline` settles the conflict from it and the manifests on disk: keeping the saves here makes the other side the base with no local marker, so the next sync sees only a local change. Passwords reach rclone through stdin. `RunMirror` only reads locally and takes no claim, so it never holds up a launch.

The launch route syncs before starting the game (`Services::SavesBeforeLaunch`), under the launch claim it already holds. The timeout is a timer thread stopping the sync through `RunCancellable`, so `RunAndWait` kills whichever tool is running; once a download begins (the `before_download` callback, under the same mutex as the timer) the timer stands down, since stopping a download would leave saves half replaced. Syncing is always classified afresh, so a launch that went ahead unsynced needs no marker: the sync after play finds whatever changed. After play, the exit hook posts the backup and then the sync to the `saves` lane, and sorts the game by its tags only once both are done, so their claim can't make that move skip the game. All of this goes through `CloudFor(game)` in `Services` rather than a per-store hook, since the classification and the claims are the same for every store.

## Desktop entries

`desktop::DesktopEntries` writes a `mira-<id>.desktop` entry for each ready game and keeps them in sync after scans and game changes. `desktop_entries.*` settings are resolved per game, so a game can opt out. `Exec=` always goes through `mira launch <id>` (or the GUI), never the game's executable, so playtime and crash tracking always apply. It only touches files it created.

`steam::SyncGridArt` does the same for Steam's library with `steam.sync_art` on: a Steam game's picked cover, hero, logo and icon are copied into each account's `config/grid/` under Steam's names (`<appid>p`, `_hero`, `_logo`, `_icon`), after each pick and for the whole library when the setting turns on. Only picks go, since Mira's automatic art for a Steam game is Steam's own; a format Steam can't show (WebP) is left out. `steam-art.json` beside `settings.toml` lists the files Mira wrote, so it never replaces or removes any other: art set in Steam itself is renamed to `<file>.before-mira` and put back when the pick is removed or the setting turns off.

## Streaming

Games are streamed with [Moonlight and Sunshine](https://github.com/moonlight-stream/moonlight-docs/wiki/Setup-Guide), which the user installs, pairs and configures. Mira never does any of that, and has no network API of its own.

The server side is `stream::SyncSunshineApps` (`src/stream/SunshineApps.cpp`). With `stream.serve_games` on, each ready game that isn't hidden or an app has an entry in Sunshine's `apps.json` that runs `mira stream-serve <id>`; that command marks an entry as Mira's, and no other entry is changed. Sunshine reads the file again on every request for the list, so nothing restarts. It syncs shortly after any game event and after each scan, writes only on a change, keeps what the user added to an entry of Mira's for when its game is back (`stream-covers/dropped.json`), and keeps the file from before its first write as `apps.json.before-mira`. Sunshine only sends PNG covers, so they are converted into `stream-covers` beside `mira.db`.

Steam's window doesn't run while the server's monitors are off, and a game started through Steam then waits for it. Sunshine can turn them on with a prep command of the user's.
