# `mira` command-line client

`mira` is a REST client over the same Unix socket and API the GUI uses (see [`api.md`](api.md)). It never reads `settings.toml` or the library database itself. Every command except `daemon` and `setup` needs a running `mirad`.

```sh
mirad &
mira status
```

A failed command prints `mirad`'s message, then its hint and the command that fixes it when the error carries one:

```text
mira: searching SteamGridDB needs an API key (HTTP 502)
      Add a free SteamGridDB API key. Steam games don't need one.
      Try: mira config set steamgriddb.api_key <value>
```

## Daemon and install

Any command other than `status` and `setup` finds Mira running, or opens it in the tray first (`mira-gui --hidden`). Without a desktop it starts `mirad` for the length of the command instead.

### `mira status`
`GET /v1/health`. Says whether Mira is running, or which socket it tried. Never starts it.

### `mira setup [--remove|--uninstall]`
Run from the AppImage (`./Mira-x86_64.AppImage setup`). Writes a `~/.local/bin/mira` wrapper with a `mira-run` link, a desktop entry with an "Uninstall Mira" action and the icon. A running Mira then points the games' menu entries at the wrapper. `--remove` undoes all of it, games' menu entries included, and `--uninstall` also deletes the AppImage after asking. Games, settings and prefixes are never touched.

### `mira watch`
Tails `GET /v1/events` and prints each event as it arrives.

## Library

### `mira scan`
`POST /v1/library/scan`. Scans every library root now and prints `added: N  missing: N  restored: N`. The watcher only reacts to changes, so run this after adding a root that already has games in it.

### `mira list [--status S] [--tag T]`
`GET /v1/games`, optionally filtered by status (`setting_up`, `ready`, `not_set_up`, `missing`) or tag.

```
celeste                  not_set_up [confirm] Celeste
hollow-knight            setting_up           Hollow Knight  (windows)
```

In brackets is what a game not set up waits on (`confirm`, `install` or `failed`). Games tagged `hidden` are left out unless you pass `--tag hidden`. While hidden games are locked they're left out either way, and `--tag hidden` says so.

### `mira hidden [status]` / `mira hidden unlock|lock`
`GET /v1/hidden`, `POST /v1/hidden/unlock` / `lock`. Whether hidden games have a password and are locked, and unlocking or locking them. `unlock` asks for the password without echoing it, or reads one line from a pipe. While locked, every command answers as if hidden games weren't there.

### `mira hidden password [--remove]`
`PUT /v1/hidden/password`. Sets the password, or changes or removes it, which asks for the current one first. The new one is typed twice.

### `mira show <id> [--effective]`
`GET /v1/games/{id}` as JSON. With `--effective`, `GET /v1/games/{id}/config` instead: every setting as it resolves for this game, with the layer that supplied it.

### `mira set <id> [flags...]`
Changes a game. Game fields and setting overrides go to separate endpoints:

| Flag | Endpoint |
|---|---|
| `--name`, `--exe`, `--args`, `--runner kind:name`, `--data-dir`, `--install-path`, `--tag NAME`, `--untag NAME` | `PATCH /v1/games/{id}` |
| `--override dotted.key=value`, `--unset dotted.key`, `--env KEY=VALUE` | `PATCH /v1/games/{id}/config` |

`--install-path` points the game at the folder its files were moved to, moving nothing (`mira relocate` moves them).

`--env` sets a variable in the game's `launch.env` list, which starts from Settings' list the first time; `--unset launch.env` puts the game back on Settings' list.

`--env`, `--tag`, `--untag`, `--override` and `--unset` can repeat.

```sh
mira set celeste --exe Celeste.exe --runner wine:system
mira set celeste --override scan.max_depth=8
mira set celeste --unset scan.max_depth
mira set celeste --tag hidden
```

`--tag` and `--untag` edit the current tags rather than replacing them. Override values are parsed as JSON and fall back to a plain string. Changing a game field marks the game reviewed; overrides don't.

### `mira add <install_path> <exe_path> [--name N] [--platform windows|native] [--installer]`
`POST /v1/games/manual`. Adds a game from anywhere on disk. With `--installer` it is stored `not_set_up`, waiting on its installer.

### `mira remove <id> [--delete-files] [--delete-prefix] [--delete-metadata] [--purge]`
`DELETE /v1/games/{id}`. Removes the game, keeping what you set on it for when it's added again. As in the app, a game in Mira's folders or a store's is deleted with it, so the next scan doesn't add it back (a Steam game is uninstalled from Steam, which restarts if it's open); `--delete-files` also deletes a game's own folder outside Mira's folders. `--delete-metadata` forgets the game entirely. `--purge` does all three. Files are deleted when they are inside a library root or `prefix_root`, or when they are the game's own folder outside them (see `DELETE /v1/games/{id}` in api.md); another app's files, such as a Heroic or Lutris game's, are never deleted.

### `mira relocate <id>` / `mira library relocate`
`POST /v1/games/{id}/relocate` / `POST /v1/library/relocate`. Moves a game's files and prefix into Mira's layout, named per `prefix_naming`.

## Playing

### `mira launch <id> [--here|--stream] [--saves keep_local|use_cloud|skip] [file...]` / `mira stop <id>`
`POST /v1/games/{id}/launch` / `stop`. A Steam game under the default `steam.launch_mode` is started through `steam -silent -applaunch <appid>` and isn't tracked. A game a missing runner kept from being set up is provisioned again first. Files are passed to a Microsoft 365 app to open. When a GOG or Epic game's saves changed both here and in the cloud, the launch is refused and prints the three ways to start it; `--saves` picks one (`keep_local` uploads this computer's saves, `use_cloud` downloads the cloud's after a backup, `skip` starts without syncing). `--here` and `--stream` pick whether a game that can be streamed runs on this computer or on the one in `stream.server`; without either it runs where it last did.

### `mira stream-serve <id>`
What Sunshine runs on the server side of a stream (`stream.serve_games`): launches the game, then stays until it exits. SIGTERM, which Sunshine sends when the player ends the stream, stops the game. A game that's already running is streamed as it is and stopped the same way. When its saves changed both here and in the cloud, it starts with the ones here and leaves the conflict to be settled.

### `mira run <id> --exe PATH [--args ARGS]`
`POST /v1/games/{id}/run`. Runs any executable in the game's prefix, creating the prefix first if needed. This is the manual way to run an installer:

```sh
mira run my-game --exe UplayInstaller.exe
mira set my-game --exe MyGame.exe
mira confirm my-game --name "My Game"
```

### `mira install <id> [--interactive] [--installer PATH] [--into ROOT]`
`POST /v1/games/{id}/install`. Runs the installer of a game that isn't set up; what it installed is then confirmed with `mira confirm`. Inno Setup, NSIS and MSI installers run silently, anything else (or `--interactive`) is shown. `--installer` picks the installer by hand (a relative path is looked up in the game's folder first, then the current one) and also works for any other game not set up. `--into` makes the game's prefix, where it installs, on that library root's disk, for an installer on a disc or mounted image (the first root when it's left out). `--info` shows the installer's path, size, format, silent arguments and the library roots it can install into; `--progress` shows install progress.

### `mira confirm <id>`
`POST /v1/games/{id}/confirm`. Sets up a game that isn't: `--name`, `--exe`, `--app` or `--game`, `--installer` or `--program` and `--steam-appid` (0: not on Steam) answer for it, and anything left out keeps what Mira picked.

### `mira tricks <id> <verb>`
`POST /v1/games/{id}/tricks`. Runs a winetricks verb in the game's prefix in the background. Watch for `tricks.finished` or `tricks.failed`.

### `mira gamemode status`
`GET /v1/gamemode/status`. Whether GameMode is installed and whether its daemon is reachable.

## Stores

### `mira library [source]`
`GET /v1/library`. What each account owns, marked `[installed]` when Mira tracks it and `[hidden]` when hidden:

```
epic     e8bbb84be35640cda646233152ff3428  [installed]           Brotato
epic     d26da9e047e4440a80781f13a8b7c062               [hidden]  Botanicula
```

A source that isn't set up lists nothing. Steam needs `steam.web_api_key` and `steam.steamid64` to list games that aren't installed.

### `mira library hide|unhide <source> <ref>...`
`POST /v1/library/hidden`. Hides or shows owned titles. An installed one's game gets or loses the `hidden` tag; one not installed stays hidden once it is.

### `mira library install <source> <ref> [<library>]` / `mira library update <source> <ref>`
`POST /v1/library/install` / `update`. `<ref>` is the id `mira library` prints. The download runs in the background; watch for `library.install.finished`. `<library>` picks the Steam library to install into (one of `GET /v1/steam/libraries`); with several and none given, Steam's dialog asks. A Steam install skips Steam's dialog when it safely can, with the account Steam is signed in as (Steam restarts), and finishes once Steam has installed the game; otherwise Steam's own dialog opens and the game shows up once Steam has finished. Steam updates its own games.

### `mira steam scan`
`POST /v1/steam/scan`. Adds or updates installed Steam games and prints `added: N  updated: N`.

### `mira steam status online|invisible`
`POST /v1/steam/status`. Sets your Steam friends status. Fails while Steam isn't running.

### `mira lutris import`
`POST /v1/lutris/import`. Imports games from Lutris's database.

### `mira heroic import`
`POST /v1/heroic/import`. Imports the games Heroic Games Launcher installed.

### `mira store [list]`
Lists the stores: `epic`, `gog`, `itch`, `amazon` and `humble`. Each wraps a command-line tool and shares one set of verbs, `mira store <id> <verb>` (see [Stores](api.md#stores)).

### `mira store <id> status|setup|login [credential]|logout|import`
- `status` (the default) shows whether the store's tool is installed and the account signed in.
- `setup` downloads the tool into `~/.config/mira/tools` and waits for it. Run it again to update.
- `login` prints the sign-in URL, then reads back what to paste: Epic's `authorizationCode` or the whole JSON the page shows; GOG's `code` or the whole redirect URL; the amazon.com URL Amazon's login ends on; an itch.io API key from [itch.io/user/settings/api-keys](https://itch.io/user/settings/api-keys); or Humble's `_simpleauth_sess` cookie. Pass the credential as an argument to skip the prompt.
- `logout` forgets the sign-in. Not for Humble.
- `import` adds what the tool reports as installed, with the store as its source. Not for Humble. GOG only looks under `gog.install_root` (default `~/Mira/Games/GOG`).

Epic wraps [Legendary](https://github.com/legendary-gl/legendary) (which needs `python3`), GOG [gogdl](https://github.com/Heroic-Games-Launcher/heroic-gogdl) (which needs `python3`), itch.io [butler](https://itch.io/docs/butler/) (`mirad` keeps one `butler daemon` connection open, so a change to `itch.butler_bin` needs a restart), Amazon [nile](https://github.com/imLinguin/nile) and Humble [humble-cli](https://github.com/smbl64/humble-cli). Install titles with `mira library install <source> <id>`.

### `mira store itch collections [list | add <link> | remove <id>]`
Manages the collections whose games show in `mira library itch`: your own plus any added by link. Free games from them can be installed.

### `mira store humble bundles | download <bundle-key> [items]`
Humble has no installs, only downloads, so it isn't part of `mira library`. `bundles` lists purchased bundles. `download` fetches items (humble-cli's `1,3,5-7` syntax) into `<humble.download_root>/<bundle_key>/` and waits. Add the result with `mira add`.

### `mira launcher list|install|import|open`
Battle.net (`battlenet`), Ubisoft Connect (`ubisoft`), the EA app (`ea`) and Microsoft 365 (`office`), each in its own prefix. Microsoft 365's apps (Word, Excel, ...) are imported as apps.

- `install <id>` sets up the prefix, installs the launcher and imports its games.
- `import <id>` imports games installed through the launcher since.
- `open <id> [--launch REF | --install REF]` opens the launcher, or asks it to launch or install a game.

### `mira desktop-entries list` / `import <id>...`
`GET /v1/desktop-entries/candidates` / `POST /v1/desktop-entries/import`. Lists installed `.desktop` entries and adds the chosen ones as games.

## Metadata

### `mira achievements <id> [--refresh]`
`GET /v1/games/{id}/achievements`. Lists a Steam, GOG or Epic game's achievements as last checked, unlocked ones marked `[x]` with their date and rarity. `--refresh` asks the store again first and waits for it.

### `mira saves <id>`
`GET /v1/games/{id}/saves`. Prints whether Mira keeps the game's saves and why not, the list entry it matched and how, then each save location with how many files and bytes are there, or why it isn't read, then why the last backup after play failed, if it did, and the backups, newest first.

### `mira saves backup <id>`
`POST /v1/games/{id}/saves/backup`, waiting for the job. Prints the new backup's id, or the newest one's when nothing changed.

### `mira saves restore <id> <backup>` / `delete <id> <backup>`
`POST /v1/games/{id}/saves/restore` (waiting for the job) / `DELETE /v1/games/{id}/saves/{backup}`. `restore` puts a backup's files back after backing up what's there, and prints the command that undoes it. `delete` deletes one backup.

### `mira saves folder <id> add <path> [<name pattern>]` / `remove <pattern>`
`POST /v1/games/{id}/saves/folders`. `add` adds a file or folder the game keeps saves in that Mira doesn't know about (a relative path is taken from the current folder), or with a name pattern (`'*.rvdata2'`) only the folder's files matching it; `remove` takes one out by its pattern, as `mira saves <id>` lists it. Prints the game's list after the change.

### `mira saves pin <id> <backup>` / `unpin <id> <backup>`
`PATCH /v1/games/{id}/saves/{backup}`. A pinned backup is kept however many newer ones are taken, and doesn't count toward `saves.keep`; `unpin` lets it go with the rest. The game's backups list marks pinned ones.

### `mira saves cloud <id> check|sync|download|upload`
`POST /v1/games/{id}/saves/cloud`, waiting for the job. Prints the state with the game's store's cloud or the connected remote, then each cloud location's state, folder and whether it was moved.

### `mira saves remote [status]` / `connect <provider>` / `test` / `sync` / `disconnect`
`/v1/saves/remote`. `connect` takes `--name`, `--folder`, `--ca-file`, `--mirror` and the provider's settings (`--url`, `--user`, `--host`, `--port`, `--key-file`, `--endpoint`, `--region`, `--access-key-id`), asks for the password or secret without echo, prints an SSH server's fingerprints to confirm, and the address to sign in at for OneDrive and Dropbox. `sync` syncs every game now; `--mirror` makes `test` and `disconnect` mean the mirror.

### `mira saves manifest [--update]` / `search <name>`
`GET /v1/saves/manifest` / `GET /v1/saves/entries?q=`. `manifest` prints where the list of save locations comes from, how many games it holds and when it was downloaded and checked; `--update` checks for a newer one first and waits for it. `search` lists the entries whose name contains `<name>`, for setting a game's `saves.manifest_name`.

### `mira metadata <id> [--refresh | --matches [QUERY] | --wrong | --match N | --match-id ID]`
`GET /v1/games/{id}/metadata`. Prints the cached store info. `--refresh` fetches it again in the background. `--matches` lists SteamGridDB matches for the name, starred where the art comes from. `--wrong` moves to the next match, `--match N` picks one from the list (`0` is the top match) and `--match-id` takes a SteamGridDB id.

## Runners

| Command | Endpoint | What it does |
|---|---|---|
| `mira runners` | `GET /v1/runners` | Installed Proton and Wine builds. |
| `mira runners sources [proton\|wine]` | `GET /v1/runners/sources` | Where builds download from, preferred first. |
| `mira runners catalog [--kind K] [--source ID]` | `GET /v1/runners/catalog` | Releases from one source, marking installed ones. Defaults to Proton and its first source. |
| `mira runners download --kind K --tag TAG [--source ID]` | `POST /v1/runners/download` | Downloads and installs a release in the background. |
| `mira runners updates` | `GET /v1/runners/updates` | Installed builds with a newer release, once it has gone 72 hours without a newer one. |
| `mira runners update <kind:name>` | `POST /v1/runners/update` | Installs the newer release and moves runner settings and the games whose build Mira picked onto it; games set to the build by hand stay on it. The old build stays. |
| `mira runners remove <kind:name>` | `DELETE /v1/runners/{kind}:{name}` | Removes a build. Only builds inside the search paths can be removed. |
| `mira runners tools [install umu\|winetricks\|rclone]` | `GET /v1/runners/tools` | Shows umu-launcher and winetricks, or installs one of the three. |
| `mira runners schema <kind>` | `GET /v1/runners/{kind}/schema` | What `runner_config` accepts for that kind. |

## Settings

### `mira config get|set|list|reset`

- `get <key>` reads one setting by dotted key, a secret such as `steamgriddb.api_key` included (the API leaves secrets out otherwise).
- `set <key> <value>` sets one, parsing the value as JSON with a string fallback.
- `list` prints every setting's key, type, scope and description.
- `reset [key]` resets one setting or all of them.

Keys under `frontend.` go to `frontend.toml` unvalidated, for example `mira config set frontend.theme dark`. `list` doesn't show them.
