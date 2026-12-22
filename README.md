# Hen Reloader

Homebrew for the Nintendo Switch 2 running [kaiHEN](https://github.com/SeanHeuc/kaihen)
that reloads kaiHEN itself — HEN, RO and all plugins — **without restarting the
console**.

Copy a new kaiHEN release to the SD card (`sdmc:/kaihen/bin/hen/main` and
`sdmc:/kaihen/bin/ro/main`), launch this app from hbmenu, press **A**, and kaiHEN
replaces itself in place. The new HEN then restarts every plugin. No reboot
needed.

## Features

- **[A] Reload HEN+RO** — replaces the running HEN and RO with the ones in
  `sdmc:/kaihen/bin/` (HEN homebrew command 107). After the handover the app
  tells you to press the **HOME** button to go to the HOME Menu and restart
  hbmenu from there (launch a game holding **R**) — exiting with **A**/**[+]**
  back into the loader crashes, because the old hbmenu's sessions belonged to
  the old HEN. The result of
  every reload is written to `sdmc:/kaihen/hen-reload.txt`.
- **Plugin list + individual restart** — running plugins are listed
  individually (**Up**/**Down** to select). **[Y]** gracefully restarts the
  selected plugin (action *Restart*, command 100), **[B]** force-restarts it.
  Plugins whose `toolbox.json` sets `"requires_reboot": true` are shown as
  **[STATIC]** and are blocked from both actions (and block a full HEN reload
  while running): they have no safe shutdown, so reboot the console instead.
  Plugins whose process state is unknown are likewise blocked.
- **[X] Cancel a waiting reload** — shown only while a reload is actually
  waiting (`GetReloadStatus` phase *Waiting*), command 106.
- **[+] Exit** — back to hbmenu (only before a reload has handed over).

The screen shows the running HEN's PID/protocol version, whether this HEN
supports reloading, whether new `hen/main` + `ro/main` files are present on the
SD card, the last reload's result, and the list of running plugins.

## Requirements

- Nintendo Switch 2 with kaiHEN installed (a build whose HEN answers commands
  100–107, protocol version 14). The first installation of such a build still
  needs one console restart — after that, updates no longer do.
- For building: Windows with [devkitPro](https://devkitpro.org/) for Switch 2
  (`libounce` + `libkaihen` portlibs), providing `aarch64-none-elf-gcc`,
  `elf2nro` and `nacptool`.

## Installation

1. Build `HenReloader.nro` (see below), or copy a release binary.
2. Copy it to the SD card:

   ```text
   HenReloader.nro  ->  sdmc:/switch/HenReloader.nro
   ```

3. On the Switch, launch it from hbmenu (hold **R** while launching a game).

## Usage

To update kaiHEN without restarting the console:

1. Copy the new release's `kaihen/bin/hen/main` and `kaihen/bin/ro/main` over
   the ones on the SD card (`sdmc:/kaihen/bin/hen/main`,
   `sdmc:/kaihen/bin/ro/main`). The app checks both files are present before
   doing anything.
2. Launch **Hen Reloader** from hbmenu and press **A**.
3. Wait for the handover, then follow the on-screen instruction: press the
   **HOME** button to go to the HOME Menu and restart hbmenu from there
   (launch a game holding **R**). Do not exit with **A**/**[+]** — returning
   to the loader crashes. The fresh hbmenu talks to the new HEN/RO, and
   `sdmc:/kaihen/hen-reload.txt` has the report.

To reload only one plugin (e.g. after updating its `.nso` at
`sdmc:/kaihen/plugins/<name>/<name>.nso`), launch the app, select it with
**Up**/**Down**, and press **Y** (graceful) or **B** (force). **[STATIC]**
plugins cannot be restarted this way — reboot the console instead. Fallback: a loose `<name>.nso` dropped directly in
`sdmc:/kaihen/plugins/` also works — kaiHEN auto-migrates it into
`sdmc:/kaihen/plugins/<name>/` at boot, on a HEN reload, or when the plugin
is started, before restarting it. (Older kaiHEN builds wrote packages to
`sdmc:/kaihen/plugin-packages/`; current builds write `<name>.nsp` next to
the `.nso` in its folder and remove that legacy folder at boot.)

## Building

Requires Windows and devkitPro under `C:\devkitPro` (or set `DEVKITPRO`):

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1
```

This compiles `src/main.c`, generates the NACP (name *Hen Reloader*, author
*FerreirPablo*, version 1.0.0) with `nacptool`, and packs `HenReloader.nro`
with the embedded `icon.jpg`. `.\build.ps1 -Clean` removes build output.

## Project structure

```text
kaihen-henreloader/
├── src/
│   └── main.c        # The whole app: HEN session, reload + plugin actions
├── icon.jpg          # 256x256 icon embedded in the .nro
├── build.ps1         # Build script (devkitPro)
├── README.md
└── LICENSE
```

## Author

FerreirPablo

## License

This software is released into the public domain under the
[Unlicense](LICENSE) — you may copy, modify, publish, use, compile, sell or
distribute it for any purpose, with no restrictions.

