# CLAUDE.md

Guidance for Claude Code when working in this repository.

## Before pushing — always check first

**This repo is public** (`github.com/jurassic73/irrigation_control`). Run these and
actually read the output before any `git push`:

```bash
git status --short --branch              # what's staged, how far ahead of origin
git diff origin/main..HEAD --stat        # every file about to go up
git ls-files -- src/secrets.h src/location.h .claude   # must print nothing
git diff origin/main..HEAD | grep -inE "password|api[_-]?key|token|secret|ssid *="
```

Confirm the file list before pushing. Ask before pushing to `main` — it is the default
branch and undoing a public push means a force-push.

## Never commit these

| Path              | Why                                                        |
| ----------------- | ---------------------------------------------------------- |
| `src/secrets.h`   | WiFi credentials                                           |
| `src/location.h`  | Home coordinates                                           |
| `.claude/`        | Local tool settings and permission allowlists — machine-specific noise |

All three are listed in `.gitignore`, but **`.gitignore` has no effect on files that are
already tracked**. `.claude/settings.json` and `.claude/settings.local.json` sat tracked
and were pushed publicly for a long time despite the rule being there. Verify with
`git ls-files -- <path>` rather than trusting `.gitignore`.

Stage specific paths (`git add src/main.cpp README.md`). Avoid `git add -A` — it silently
picks up tracked files you did not mean to touch, which is how those settings files kept
riding along.

## Verify on hardware, not just the compiler

A clean build proves very little here. Changes to scheduling, flow math, or persistence
should be checked against the real device before being called done: flash it, read the
boot log over serial, and exercise the affected endpoint over HTTP.

**Never sweep or fuzz endpoints blindly.** `/clearcl` erases the change log and
`/alloff`, `/relay` and `/runprogram` actuate valves. A blanket "POST every endpoint to
check it responds" loop destroyed the live change log once. Exclude destructive
endpoints explicitly and test method routing against an idempotent one.

Changes to `src/rules.h` (weather decision, next-run time) need `tests/host/run.sh`
to pass; add a case for every rule change. On a Mac whose Command Line Tools linker is
older than the newest SDK, run it as
`SDKROOT=/Library/Developer/CommandLineTools/SDKs/MacOSX26.sdk tests/host/run.sh`.

Flashing: build with `pio run`. The first 1.3.0 flash is over USB (right-hand USB-C
port); after that, upload over WiFi with `espota.py` as in the README, using
`OTA_PASSWORD` from the local `src/secrets.h`. Never print the password. On a Mac with
the firewall on, run espota with `/usr/bin/python3` and `-I <Mac IP>`, or the
controller cannot connect back ("No response from device").

Keep the platform pinned to core 2.0.17 (see `platformio.ini`): a core 3 build reads
the LittleFS logs as the wrong size and drops them. This happened once, on
2026-12-03, and was undone by restoring the LittleFS partition from a full-flash
backup. Before flashing a build from a new toolchain, back up the flash
(`esptool.py read-flash 0 0x800000`, about 12 min at 115200 baud).

Every `POST` needs an `X-Irrigation: 1` header since 1.3.0; without it the controller
answers 403. Include it in any curl test.

Running a zone on the bench with no water attached records a dry run. Once a zone has a
learned flow baseline, any dry run over 30 seconds trips a false low-flow alarm, so keep
bench tests under 30 seconds.

## Data that lives on the device

Logs are on the LittleFS partition (`hist.bin`, `temp.bin`, `wlog.bin`, `clog.json`) and
config is in NVS. Flashing firmware leaves both alone. `pio run -t uploadfs` would erase
all four log files — do not add it to the flash workflow.

## Pending for the next flash

Owner, 2026-12-03 (not done yet; do it the next time the controller is flashed):

- Rename the web page from "Irrigation Control" to "Drip Control": the `<title>` and
  the `<h1>` in `src/main.cpp` (search for "Irrigation Control"), and the link text in
  `irrigation-widget.html`. This controller runs the small drip lines; Home Assistant
  calls it the Drip controller (entities `*.drip_*`), and the main-yard irrigation
  controller is a different device.
- Change only the visible name. Keep the repo name, the `X-Irrigation` header and the
  API as they are: Home Assistant depends on them.
- Bump `FW_VERSION` to 1.3.1, and delete this section once the new firmware is on the
  controller.
- The owner plans to bring the controller indoors and flash it over USB; an
  over-the-air update (README, "Over-the-air updates") works too since 1.3.0.
