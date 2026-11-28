#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 w2k48-recomp contributors
"""Configure the Flatpak build of the recompiled game, like ./configure in other projects.

It checks, fetches (the only networked step), writes the generated manifest and the build command, and prints how
to run it. It builds nothing, installs nothing and never uses sudo.

    python3 configure.py --game PATH [PATH ...] [--game PATH ...]   configure
    python3 configure.py --clean [--yes]                            remove everything under build/ (dist/ is kept)

--game takes your own PCSA00015 dump, APP_VER 01.04 with the DLC, in any of these forms:
  - zips of the game, of the 01.04 patch and of the DLC (any names; found by their PARAM.SFO; a glob is fine);
  - a Vita3K data directory (ux0/app/PCSA00015, ux0/addcont/PCSA00015, ...);
  - a directory with eboot.elf and data/ (or an eboot.elf and a data directory given separately).
Here the paths are only checked for existence and read access. The first build step validates the dump (version,
patch, DLC, every data file's hash) and stops with a message if it is wrong. The inputs are mounted read-only into
the build; nothing is copied or written to them. The bundle CONTAINS YOUR GAME: keep it to yourself.

Host requirements: python3 (3.8+, standard library only), git and flatpak. The Flatpak SDK is used only to download
FFmpeg when the host has no curl; the build itself runs in org.flatpak.Builder. Missing Flatpak refs: the install
command is printed. For a native build without Flatpak, see BUILDING.md.
"""
import argparse
import glob
import hashlib
import json
import os
import re
import shlex
import shutil
import stat
import subprocess
import sys
import tempfile

APP_ID = "io.github.flukeflipflop.w2k48-recomp"  # placeholder app id: the one place to change it (and rename packaging/flatpak/<id>.*)
SDK_VERSION = "25.08"
REQUIRED_REFS = [  # (application, branch)
    ("org.flatpak.Builder", "stable"),
    ("org.freedesktop.Sdk", SDK_VERSION),
    ("org.freedesktop.Platform", SDK_VERSION),
    ("org.freedesktop.Sdk.Extension.llvm21", SDK_VERSION),
]
FLATHUB_ADD = "flatpak remote-add --user --if-not-exists flathub https://dl.flathub.org/repo/flathub.flatpakrepo"

DEFAULT_JOBS = 4       # the build uses 4 jobs unless --jobs says otherwise (user ruling)
MIN_RAM_GB = 11        # the full build peaks near 10 GB at 4 jobs: below this only a warning is printed
DISK_NEEDED_GB = 25    # build state, the bundle and the game data (which is kept twice)

ROOT = os.path.dirname(os.path.abspath(__file__))
PACKAGING = "packaging/flatpak"
BUILD_DIR = "build/flatpak"      # generated manifest + metainfo + build.sh, flatpak build dir, local repo
STATE_DIR = BUILD_DIR + "/state"  # flatpak-builder's cache
HASH_CACHE = BUILD_DIR + "/game-hash-cache.json"
BUNDLE = "dist/w2k48-recomp.flatpak"
VITA3K_BUILD = "build/vita3k"    # the native build tree; the same FFmpeg zip serves the native build and the Flatpak
FFMPEG_ZIP = VITA3K_BUILD + "/external/ffmpeg.zip"
VITA3K = "third_party/Vita3K"

# Vita3K's nested submodules that the build reads (hand-written on purpose; tools/vita3k_prepare.sh has the same list).
VITA3K_NESTED = [
    "dynarmic", "sdl", "fmt", "spdlog", "glslang", "SPIRV-Cross", "xxHash", "ffmpeg", "VulkanMemoryAllocator-Hpp",
    "LibAtrac9", "concurrentqueue", "stb", "pugixml", "yaml-cpp", "printf", "psvpfstools", "libfat16", "capstone",
    "dlmalloc", "cubeb", "dirent", "vita-toolchain", "nativefiledialog-extended", "tracy", "googletest", "substitute",
    "libadrenotools", "boost",
]

# What each Flatpak module reads, as git pathspecs (Markdown is left out of both keys: documentation edits must not
# rebuild anything). flatpak-builder cannot see a mounted tree, so each module carries a key of its inputs in its env.
NOT_MARKDOWN = ":(exclude,glob)**/*.md"
IMPORT_KEY_PATHS = ["src/importer", "tools/setup_game.py", "tools/merge_dlc.py", "tools/psarc.py",
                    "data/eboot.sha256", "data/game-data.sha256"]
TREE_KEY_PATHS = ["src", "data", "Makefile", "third_party", ":(exclude)" + VITA3K,
                  "tools/vita3k_prepare.sh", "tools/fetch_deps.sh",
                  PACKAGING + "/build.sh", PACKAGING + "/w2048-toolchain.cmake"]
KEY_LENGTH = 32


class ConfigureError(Exception):
    pass


def die(message):
    print("error: " + message, file=sys.stderr)
    sys.exit(1)


def warn(message):
    print("warning: " + message, file=sys.stderr)


def run(cmd, cwd=ROOT, env=None, show=False, check=True):
    """Run a command and return its stdout. On failure the command and everything it printed are shown."""
    if show:
        print("+ " + " ".join(shlex.quote(c) for c in cmd), flush=True)
        result = subprocess.run(cmd, cwd=cwd, env=env)
        out = ""
    else:
        result = subprocess.run(cmd, cwd=cwd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                universal_newlines=True)
        out = result.stdout
    if check and result.returncode != 0:
        detail = "" if show else "\n" + (result.stdout + result.stderr).rstrip()
        raise ConfigureError("command failed (exit %d): %s%s" % (result.returncode, " ".join(cmd), detail))
    return out


def git(*args, cwd=ROOT, env=None):
    return run(["git"] + list(args), cwd=cwd, env=env).rstrip("\n")


def sdk_cmd(*command, network=False):
    """A command that runs inside org.freedesktop.Sdk with this checkout writable."""
    opts = ["flatpak", "run", "--user", "--filesystem=" + ROOT, "--cwd=" + ROOT]
    if network:
        opts.append("--share=network")
    return opts + ["--command=" + command[0], "org.freedesktop.Sdk//" + SDK_VERSION] + list(command[1:])


# ----------------------------------------------------------------------------- checks

def check_flatpak():
    print("== Flatpak")
    if not shutil.which("flatpak"):
        raise ConfigureError("flatpak is missing: install it with your distribution's package manager "
                             "(https://flatpak.org/setup/)")
    print("ok: " + run(["flatpak", "--version"]).strip())
    problems = []
    remotes = run(["flatpak", "remotes", "--user", "--columns=name"]).split()
    if "flathub" in remotes:
        print("ok: flathub remote")
    else:
        problems.append("MISSING flathub remote:  " + FLATHUB_ADD)
    installed = set()
    for line in run(["flatpak", "list", "--user", "--columns=application,branch"]).splitlines():
        parts = line.split()
        if len(parts) >= 2:
            installed.add((parts[0], parts[1]))
    missing = []
    for app, branch in REQUIRED_REFS:
        if (app, branch) in installed:
            print("ok: %s//%s" % (app, branch))
        else:
            missing.append("%s//%s" % (app, branch))
    if missing:
        problems.append("MISSING: " + " ".join(missing) + "\n  install with (this script installs nothing):  "
                        "flatpak install --user flathub " + " ".join(missing))
    if problems:
        raise ConfigureError("\n".join(problems) + "\ninstall what is missing, then run configure.py again")


def resolve_game_paths(args_games):
    """Expand globs, make paths absolute, check they exist and can be read (nothing else; the build validates)."""
    print("== game inputs (existence and read access only; the build validates them)")
    paths = []
    for given in args_games:
        matches = [given] if os.path.exists(given) else sorted(glob.glob(given))
        if not matches:
            raise ConfigureError("not found: " + given)
        for m in matches:
            p = os.path.realpath(m)
            if not os.access(p, os.R_OK):
                raise ConfigureError("not readable: " + m)
            if os.path.isdir(p) and not os.access(p, os.X_OK):
                raise ConfigureError("not searchable: " + m)
            if p not in paths:
                paths.append(p)
            print("ok: " + p)
    return paths


# ----------------------------------------------------------------------------- sources

def fetch_sources():
    print("== sources (the only network step; idempotent)")
    nested_missing = [m for m in VITA3K_NESTED if not os.path.exists(os.path.join(ROOT, VITA3K, "external", m, ".git"))]
    if not os.path.exists(os.path.join(ROOT, VITA3K, ".git")) or nested_missing:
        run(["git", "submodule", "update", "--init", "--depth", "1", VITA3K], show=True)
        run(["git", "-C", VITA3K, "submodule", "update", "--init", "--recursive", "--depth", "1"], show=True)
    else:
        print("ok: submodules (%s and its nested submodules)" % VITA3K)
    fetch_env = dict(os.environ, VITA3K_DIR=os.path.join(ROOT, VITA3K))
    check = ["bash", "tools/fetch_deps.sh", "--check", "--build-dir", VITA3K_BUILD]
    have_zip = os.path.isfile(os.path.join(ROOT, FFMPEG_ZIP)) and subprocess.run(
        check, cwd=ROOT, env=fetch_env, stdout=subprocess.DEVNULL).returncode == 0
    if have_zip:
        print("ok: FFmpeg zip (%s, sha256 matches data/deps.sha256)" % FFMPEG_ZIP)
    else:
        download = ["bash", "tools/fetch_deps.sh", "--build-dir", VITA3K_BUILD]
        if shutil.which("curl"):
            run(download, env=fetch_env, show=True)
        else:  # no curl on the host: it is in the SDK
            run(sdk_cmd(*download, network=True), env=fetch_env, show=True)
    sha = read_ffmpeg_sha()
    return os.path.join(ROOT, FFMPEG_ZIP), sha


def read_ffmpeg_sha():
    with open(os.path.join(ROOT, "data/deps.sha256")) as f:
        sha = f.readline().split()[0]
    if len(sha) != 64:
        raise ConfigureError("data/deps.sha256 has no sha256 in its first field")
    return sha


# ----------------------------------------------------------------------------- version

def compute_version():
    """Version from the tags reachable from HEAD: exact tag vX.Y.Z -> X.Y.Z; N commits after -> X.Y.Z-dev.N+g<sha12>;
    no tag -> 0.0.0-dev.<UTC commit time>+g<sha12>. A work tree with uncommitted changes gets .dirty appended."""
    if not os.path.exists(os.path.join(ROOT, ".git")):
        raise ConfigureError(ROOT + " is not a git checkout (a GitHub \"Source code\" zip or tar.gz has no .git and no submodules). "
                             "Get the source with: git clone --recursive --shallow-submodules https://github.com/FlukeFlipFlop/w2k48-recomp")
    describe = git("describe", "--tags", "--long", "--always", "--abbrev=12", "--match", "v[0-9]*", "HEAD")
    commit_time = git("show", "-s", "--format=%cd", "--date=format-local:%Y%m%d%H%M%S", "HEAD",
                      env=dict(os.environ, TZ="UTC"))
    m = re.match(r"^v([0-9][0-9A-Za-z.+_-]*)-([0-9]+)-g([0-9a-f]+)$", describe)
    if m and m.group(2) == "0":
        version = m.group(1)
    elif m:
        version = "%s-dev.%s+g%s" % (m.group(1), m.group(2), m.group(3))
    else:
        version = "0.0.0-dev.%s+g%s" % (commit_time, describe)
    dirty = bool(git("status", "--porcelain", "--ignore-submodules=all"))
    if dirty:
        version += ".dirty"
    return version, git("log", "-1", "--format=%cs", "HEAD"), dirty


# ----------------------------------------------------------------------------- content keys

def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(8 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


class GameHasher:
    """sha256 of the game input files, cached by (absolute path, size, mtime_ns): an unchanged file is hashed once;
    a touched file is hashed again and gives the same key if its content is the same."""

    def __init__(self, cache_path):
        self.cache_path = cache_path
        try:
            with open(cache_path) as f:
                self.old = json.load(f)
        except (OSError, ValueError):
            self.old = {}
        self.new = {}
        self.hashed = 0

    def file_hash(self, path):
        st = os.stat(path)
        key = "%s|%d|%d" % (path, st.st_size, st.st_mtime_ns)
        digest = self.old.get(key)
        if digest is None:
            print("  hashing %s (%.1f GB)" % (path, st.st_size / 1e9), flush=True)
            digest = sha256_file(path)
            self.hashed += 1
        self.new[key] = digest
        return digest, st.st_size

    def input_files(self, paths):
        """(label, path) for every file: a file input is labelled by its content only, a directory's files by their
        path inside it."""
        for p in paths:
            if os.path.isdir(p):
                for d, dirs, files in os.walk(p):
                    dirs.sort()
                    for name in sorted(files):
                        full = os.path.join(d, name)
                        if os.path.isfile(full):
                            yield os.path.relpath(full, p), full
            else:
                yield "", p

    def game_key(self, paths):
        lines = []
        for label, full in self.input_files(paths):
            digest, size = self.file_hash(full)
            lines.append("%s %d %s" % (digest, size, label))
        self.save()
        return short_hash("\n".join(sorted(lines)))

    def save(self):
        os.makedirs(os.path.dirname(self.cache_path), exist_ok=True)
        fd, tmp = tempfile.mkstemp(dir=os.path.dirname(self.cache_path), suffix=".tmp")
        with os.fdopen(fd, "w") as f:
            keep = {k: v for k, v in self.old.items() if os.path.exists(k.rsplit("|", 2)[0])}  # other inputs stay cached
            keep.update(self.new)
            json.dump(keep, f, indent=0, sort_keys=True)
        os.replace(tmp, self.cache_path)


def short_hash(text):
    return hashlib.sha256(text.encode()).hexdigest()[:KEY_LENGTH]


def tree_key(pathspecs):
    """Hash of the content of every tracked or untracked-not-ignored file under the pathspecs (Markdown excluded),
    and of the Vita3K commit."""
    out = run(["git", "ls-files", "-z", "-c", "-o", "--exclude-standard", "--"] + pathspecs + [NOT_MARKDOWN])
    names = sorted(set(n for n in out.split("\0") if n))
    lines = [VITA3K + " " + git("-C", VITA3K, "rev-parse", "HEAD")]
    for n in names:
        full = os.path.join(ROOT, n)
        if os.path.isfile(full):
            lines.append("%s  %s" % (sha256_file(full), n))
    return short_hash("\n".join(lines))


# ----------------------------------------------------------------------------- generated files

def render_template(template, target, values):
    """The one templating function: fill every __NAME__ token from values; a leftover token is an error."""
    with open(os.path.join(ROOT, template)) as f:
        text = f.read()
    for name, value in values.items():
        text = text.replace("__%s__" % name, value)
    left = sorted(set(re.findall(r"__[A-Z0-9_]+__", text)))
    if left:
        raise ConfigureError("%s: unfilled template tokens: %s" % (template, " ".join(left)))
    os.makedirs(os.path.dirname(os.path.join(ROOT, target)), exist_ok=True)
    with open(os.path.join(ROOT, target), "w") as f:
        f.write(text)


def yaml_quote(s):
    return json.dumps(s)  # a JSON string is a valid YAML double-quoted scalar


def available_ram_gb():
    with open("/proc/meminfo") as f:
        return next(int(l.split()[1]) for l in f if l.startswith("MemAvailable")) // 1048576


def builder_command(jobs):
    q = shlex.quote
    app = os.path.join(ROOT, BUILD_DIR, "app")
    manifest = os.path.join(ROOT, BUILD_DIR, APP_ID + ".yml")
    repo = os.path.join(ROOT, BUILD_DIR, "repo")
    return [
        "flatpak run --user org.flatpak.Builder --user --force-clean --disable-download --disable-rofiles-fuse "
        "--jobs=%d --state-dir=%s --repo=%s %s %s" % (jobs, q(os.path.join(ROOT, STATE_DIR)), q(repo), q(app),
                                                       q(manifest)),
        "mkdir -p %s" % q(os.path.join(ROOT, "dist")),
        "flatpak build-bundle %s %s %s" % (q(repo), q(os.path.join(ROOT, BUNDLE)), APP_ID),
    ]


def write_build_script(jobs):
    lines = builder_command(jobs)
    path = os.path.join(ROOT, BUILD_DIR, "build.sh")
    with open(path, "w") as f:
        f.write("#!/bin/bash\n# Written by configure.py: the Flatpak build (offline), then the bundle in dist/.\n"
                "set -euo pipefail\n" + " \\\n  && ".join(lines) + "\n")
    os.chmod(path, 0o755)
    return lines


def print_next_steps(command_lines, jobs, ram_gb):
    print("""
Configured. Next, the build (offline; the first step validates your game inputs and fails early if they are wrong,
the translation after it takes about 50 minutes at --jobs 4, peak memory near 10 GB; %d GB RAM available now, --jobs %d). The command is
written to %s/build.sh:
""" % (ram_gb, jobs, BUILD_DIR))
    print("  " + " \\\n    && ".join(command_lines))
    print("""
Run it with:

  bash %s/build.sh

Then install and run the bundle (you run these; this script does not):

  flatpak install --user %s
  flatpak run %s

The bundle CONTAINS YOUR GAME (built from your own files): keep it to yourself, do not share it. The app has no network
access; for online play:  flatpak override --user --share=network %s
Remove the temporary files with:  python3 configure.py --clean   (the package in dist/ is kept)
For a native build without Flatpak, see BUILDING.md.""" % (BUILD_DIR, BUNDLE, APP_ID, APP_ID))


def check_resources(jobs):
    free_gb = shutil.disk_usage(ROOT).free // 10**9
    if free_gb < DISK_NEEDED_GB:
        warn("only %d GB free on this disk (about %d GB are needed: the build state, the bundle and the game data, "
             "which is kept twice)" % (free_gb, DISK_NEEDED_GB))
    ram_gb = available_ram_gb()
    if ram_gb < MIN_RAM_GB:
        warn("only %d GB RAM available (the build peaks near 10 GB at 4 jobs): close other programs, or pass --jobs N "
             "to configure.py to use fewer; --jobs=%d is written as asked" % (ram_gb, jobs))
    return ram_gb


# ----------------------------------------------------------------------------- clean

def human_size(n):
    for unit in "BKMG":
        if n < 1024 or unit == "G":
            return "%.1f%s" % (n, unit) if unit != "B" else "%d%s" % (n, unit)
        n /= 1024.0


def tree_size(path):
    total = 0
    for d, _dirs, files in os.walk(path):
        for name in files:
            try:
                total += os.lstat(os.path.join(d, name)).st_size
            except OSError as e:
                warn("cannot stat %s: %s" % (os.path.join(d, name), e))
    return total


def remove_tree(path):
    def make_writable(func, p, _exc):
        os.chmod(p, stat.S_IRWXU)
        func(p)
    if os.path.islink(path) or os.path.isfile(path):
        os.unlink(path)  # a symlink: remove the link, never what it points to
    else:
        for d, dirs, _files in os.walk(path):  # flatpak build dirs can hold read-only directories
            for name in dirs:
                p = os.path.join(d, name)
                if not os.path.islink(p):
                    os.chmod(p, os.lstat(p).st_mode | stat.S_IRWXU)
        shutil.rmtree(path, onerror=make_writable)


def do_clean(yes):
    build = os.path.join(ROOT, "build")
    print("Temporary files: everything under build/ (the generated manifest and build script, the flatpak-builder state and "
          "build dirs,\nthe FFmpeg download, the native build, build/game, the imported game). Not removed: dist/ (the "
          "package), the fetched\nsubmodules, your input files.")
    entries = sorted(os.listdir(build)) if os.path.isdir(build) else []
    if not entries:
        print("nothing to remove")
        return
    for name in entries:
        p = os.path.join(build, name)
        print("  %8s  build/%s" % (human_size(tree_size(p)) if os.path.isdir(p) and not os.path.islink(p)
                                  else human_size(os.lstat(p).st_size), name))
    if not yes:
        answer = input("Remove these? [y/N] ") if sys.stdin.isatty() else ""
        if answer.strip().lower() != "y":
            print("nothing removed")
            return
    for name in entries:
        print("+ rm -rf build/" + name)
        remove_tree(os.path.join(build, name))
    print("clean: done")


# ----------------------------------------------------------------------------- main

def parse_args():
    ap = argparse.ArgumentParser(
        description="Configure the Flatpak build of the recompiled game (checks, fetches sources, writes the manifest "
                    "and build/flatpak/build.sh). Installs nothing, builds nothing.",
        epilog="--game takes zips of the base game, the 01.04 patch and the DLC, a Vita3K data directory, or a directory "
               "with eboot.elf and data/. .pkg files are not supported (see README.md).")
    ap.add_argument("--game", action="append", nargs="+", metavar="PATH",
                    help="your game dump (repeatable; globs ok): zips, a Vita3K data directory, or eboot.elf + data/")
    ap.add_argument("--clean", action="store_true", help="remove everything under build/ (dist/ is kept)")
    ap.add_argument("--yes", "-y", action="store_true", help="with --clean: do not ask")
    ap.add_argument("--jobs", type=int, default=DEFAULT_JOBS, metavar="N",
                    help="parallel jobs of the build (default %d; about 10 GB of RAM at 4)" % DEFAULT_JOBS)
    ap.add_argument("--stage", choices=["full", "port"], default="full",
                    help="testing only: port stops after Vita3K's externals and the renderer port (no translation)")
    args = ap.parse_args()
    if args.clean:
        return args
    if args.yes:
        ap.error("--yes only goes with --clean")
    if not args.game:
        ap.error("--game needs at least one path (zips of the game, patch and DLC, or a Vita3K data directory)")
    if args.jobs < 1:
        ap.error("--jobs must be at least 1")
    args.game = [g for group in args.game for g in group]
    return args


def configure(args):
    if not os.path.exists(os.path.join(ROOT, ".git")):
        raise ConfigureError(ROOT + " is not a git checkout (a GitHub \"Source code\" zip or tar.gz has no .git and no "
                             "submodules). Get the source with: git clone --recursive --shallow-submodules "
                             "https://github.com/FlukeFlipFlop/w2k48-recomp")
    check_flatpak()
    games = resolve_game_paths(args.game)
    ffmpeg_zip, ffmpeg_sha = fetch_sources()
    version, date, dirty = compute_version()

    print("== content keys (flatpak-builder cannot see the mounted files, so the manifest carries these)")
    hasher = GameHasher(os.path.join(ROOT, HASH_CACHE))
    game_key = hasher.game_key(games)
    import_key = short_hash(tree_key(IMPORT_KEY_PATHS) + game_key)
    translation_key = tree_key(TREE_KEY_PATHS)
    print("game key %s (%d new file hashes), import key %s, translation key %s"
          % (game_key, hasher.hashed, import_key, translation_key))

    jobs = args.jobs
    mounts = "\n".join("        - " + yaml_quote("--filesystem=%s:ro" % p) for p in [ROOT] + games)
    values = {
        "APP_ID": APP_ID, "VERSION": version, "DATE": date, "MOUNTS": mounts,
        "GAME_ARGS": " ".join(shlex.quote(p) for p in games), "CK": ROOT,
        "IMPORT_KEY": import_key, "TREE_KEY": translation_key, "STAGE": args.stage,
        "FFMPEG_ZIP": ffmpeg_zip, "FFMPEG_SHA256": ffmpeg_sha,
    }
    render_template("%s/%s.metainfo.xml" % (PACKAGING, APP_ID), "%s/%s.metainfo.xml" % (BUILD_DIR, APP_ID), values)
    render_template("%s/%s.yml" % (PACKAGING, APP_ID), "%s/%s.yml" % (BUILD_DIR, APP_ID), values)
    print("== manifest: %s/%s.yml (version %s, stage %s)" % (BUILD_DIR, APP_ID, version, args.stage))
    if dirty:
        warn("the work tree has uncommitted changes: it is built as it is (the version ends in .dirty)")
    ram_gb = check_resources(jobs)
    print_next_steps(write_build_script(jobs), jobs, ram_gb)


def main():
    args = parse_args()
    try:
        if args.clean:
            do_clean(args.yes)
        else:
            configure(args)
    except ConfigureError as e:
        die(str(e))
    except KeyboardInterrupt:
        die("interrupted")


if __name__ == "__main__":
    main()
