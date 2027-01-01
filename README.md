# opentruck client

The mod you install to play American Truck Simulator with other people on an opentruck server. Not affiliated with SCS Software or TruckersMP.

This is a public beta. I test it with two real PCs plus scripted players, so expect crashes and missing things.

## Install it

Get the installer from the [downloads page](https://opentruck.xyz/downloads). The [guide](https://opentruck.xyz/docs/playing) covers the rest.

## Build it

You need Windows, Visual Studio 2022 with the C++ workload, and CMake.

```powershell
git clone --recursive https://github.com/OpenTruck-MP/client
cd client
tools\fetch_scs_sdk.ps1
tools\fetch_imgui.ps1
shared\tools\fetch_monocypher.ps1
shared\tools\fetch_luau.ps1
tools\deploy_client.ps1
```

Close the game before the last one. It builds both DLLs and installs them into ATS and ETS2, whichever you have (it only looks in Steam's default folder on C:).

The game shows a warning about the SDK when it starts. Click OK, it does that for every plugin.

If CMake says `shared/ is empty`, you cloned without `--recursive`. Run `git submodule update --init`.

## Before you start the game

With no `config.ini` yet, the mod makes one that joins my server as soon as you load a profile. To stop that, set `autoconnect = 0` in `%LOCALAPPDATA%\opentruck\config.ini`, or change `server` to your own.

## Game versions

- ATS 1.62.3.2 (what I test on now)
- ATS 1.62.2.2, 1.61.3.18 and 1.61.3.1
- ETS2 1.61.1.9 (ported, but nobody has run it in the game yet)

The mod uses fixed addresses in the game, so every game update needs a new table. On a version it doesn't know, it turns its game features off.

## What it sends

**Log uploads are on by default.** While you play, the mod sends its log and the game's log to the opentruck site, at most every five minutes. Your Windows user name and PC name are taken out first. Your player name and your player key's ID go with it, the secret part of the key never does. The log also has chat you could see and some positions on the map. This also happens with a build you made yourself.

To turn it off: F2 -> Settings -> Upload logs, or `upload_logs = 0` in `config.ini`.

**You're on the [live map](https://opentruck.xyz/map) by default** while you're on a server: your name, your truck and which server. The mod also tells opentruck.xyz once a minute that someone is playing, and when a job is delivered, without your name or position. F2 -> Settings -> Live map and stats has **Minimal** (only that count) and **Off**, or set `public_map` to `minimal` or `off` in `config.ini`.

The connection to the game server is encrypted if the server is new enough. The host can still read everything, and players with an older client get chat unencrypted. Don't put anything private in chat.

## Working on it

`opentruck.dll` is the plugin the game loads. It loads `opentruck_core.dll`, which has nearly everything in it, and swaps in a new one while the game is running:

```powershell
tools\deploy_client.ps1 -CoreOnly
```

F2 opens the menu. `python tools/ot_cmd.py "help"` sends a command to the running mod and prints what it logs.

## Still missing

- [ ] Horn and engine sound on other trucks
- [ ] A first run in ETS2
- [ ] 30+ players on one server (designed, not built)
- [ ] Shared AI traffic (it's in, but still being tested)

## Uses

- [SCS SDK](https://modding.scssoft.com/wiki/Documentation/Engine/SDK/Telemetry) to get loaded by the game
- [Dear ImGui](https://github.com/ocornut/imgui) for the menu
- [Luau](https://github.com/luau-lang/luau) for client plugins
- [Monocypher](https://github.com/LoupVaillant/Monocypher) for player keys and signed updates

## License

GPL v3, see [LICENSE](LICENSE).
