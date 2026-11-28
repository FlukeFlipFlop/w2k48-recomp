# Security policy

## Reporting a vulnerability

Please report privately, not in a public issue:

- GitHub: use "Report a vulnerability" under the Security tab of the repository (private
  vulnerability reporting). There is no e-mail address.

Include the version (tag or commit), what you did, what happened, and what you expected. A
minimal reproduction helps more than a long description.

This is a volunteer project. Expect an acknowledgement within about 7 days and a first
assessment within about 30 days; fixes are made on a best-effort basis. There is no bounty.
Please give us a reasonable time (90 days is a good default) before disclosing publicly. We will
credit you in the release notes unless you prefer not to be named.

## What is in scope

- The runtime's handling of files: path handling, reading and writing under `build/game/`, `cache/`
  and the save directory, parsing of game archives and asset formats, and the setup scripts.
- The runtime's network code: the `--online` client (TLS, protocol parsing, name resolution
  override) and the ad-hoc multiplayer sockets. Anything reachable from a remote peer or a
  malicious server is of interest.
- The build and fetch scripts: anything that makes the build run unexpected code, fetch an
  unpinned or unverified artefact, or write outside the repository and the documented
  locations.
- The Flatpak manifest and its permissions.

## What is out of scope

- The game itself: the translated game code is the game's, and bugs in it (for example, a
  crafted save or network packet that crashes the original game) are not bugs in this project
  unless our runtime makes them worse.
- Vulnerabilities in upstream projects (Vita3K, SDL, FFmpeg, glslang, ...): report them
  upstream. If our patch series or build makes one reachable, tell us too.
- Problems that need a malicious local user, or a malicious game archive that you chose to
  build from, beyond the file-handling issues above.
- Denial of service by running the game with unusual settings.
- Piracy questions.

## Flatpak permissions

The manifest is `packaging/flatpak/io.github.flukeflipflop.w2k48-recomp.yml`. Each `finish-args` entry, and
what it also allows:

| Permission | Needed for | Also allows |
|---|---|---|
| `--device=dri` | GPU (Vulkan) | GPU access only |
| `--socket=wayland` | the window, on a Wayland session | nothing beyond the window |
| `--socket=fallback-x11`, `--share=ipc` | the window, only when there is no Wayland session | X11 is not isolated: any X11 client can read other clients' input and windows. Used only with no Wayland session; kept on purpose |
| `--socket=pulseaudio` | sound output | recording from the microphone; there is no output-only grant. The program does not open a capture stream |
| `--device=input` | gamepads | every `/dev/input` node your user can open (needs flatpak 1.15.6 or newer; older: `--device=all`) |
| `--filesystem=xdg-data/w2k48-recomp/savedata:create` | save games, kept across uninstall | read-write access to that one directory |
| no `--share=network` | - | no network; online play and ad-hoc multiplayer need `flatpak override --user --share=network` |
| no home access | - | the app sees no other host file, except the next row |
| `xdg-config/gtk-3.0`, `gtk-4.0`, `kdeglobals`, `xdg-data/color-schemes` (all `:ro`) | added by Flatpak itself, not by our manifest (seen in `flatpak info --show-permissions`) | reading your desktop theme settings |

The bundle itself contains your game files (inside the app, read-only). It is personal: never
share it.

## Releases and tags

Releases are source only: a git tag and GitHub's source archive of it. There are no binaries
and no signed tags. A tag names a reviewed state; build from a tag rather than the branch head
if you want one, and audit what you build (see the start of this file).
