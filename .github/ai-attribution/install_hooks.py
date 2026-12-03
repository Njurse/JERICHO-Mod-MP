#!/usr/bin/env python3
"""Install the AI-attribution commit-msg and pre-push hooks into git repositories.

    python tools/install_hooks.py                 this repository
    python tools/install_hooks.py PATH [PATH...]  other working trees (e.g. mod repos)
    python tools/install_hooks.py --git-dir DIR   a bare git dir (e.g. a submodule's)
    python tools/install_hooks.py --all-mods      this repo + every JERICHO/MODS/<mod> that is a git repo
    python tools/install_hooks.py --uninstall ...  put back what was there
    python tools/install_hooks.py --dry-run ...

Only <git dir>/hooks is written: no working file is touched. The hooks are
self-contained (a copy of ai_attribution.py sits beside them), so they keep
working on any branch. Windows and Linux: the hook files are POSIX sh with LF
endings (Git for Windows runs them with its own sh) and find python3, python or
py on PATH.

  commit-msg  strips AI-agent attribution lines from the message and refuses a
              commit whose author or committer is an AI bot
  pre-push    fails if a commit being pushed carries such attribution

An existing hook that is not ours is kept as <hook>.local and still runs after
ours; the older Cursor-only hook (marker jer-no-cursor-attribution) is replaced
and saved once as <hook>.legacy-no-cursor.

core.hooksPath: a repo that sets it already uses the tracked hooks dir (see
.githooks/), so it is reported and left alone.
"""
import argparse
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MARK = "# jer-ai-attribution"
LEGACY_MARK = "jer-no-cursor-attribution"
SCRIPT = "ai_attribution.py"

FIND_PY = '''d=$(cd "$(dirname "$0")" && pwd)
py=
for c in python3 python py; do
  if "$c" -c 'import sys' >/dev/null 2>&1; then py=$c; break; fi
done
'''

COMMIT_MSG = """#!/bin/sh
%s  (installed by install_hooks.py; strips AI coding-agent attribution)
%sif [ -n "$py" ]; then
  "$py" "$d/ai_attribution.py" --commit-msg "$1" || exit $?
else
  echo "commit-msg: python not found, attribution not stripped" >&2
fi
if [ -x "$d/commit-msg.local" ]; then exec "$d/commit-msg.local" "$@"; fi
exit 0
""" % (MARK, FIND_PY)

PRE_PUSH = """#!/bin/sh
%s  (installed by install_hooks.py; blocks AI coding-agent attribution)
%sinput=$(cat)
if [ -n "$py" ]; then
  printf '%%s\\n' "$input" | "$py" "$d/ai_attribution.py" --pre-push "$@" || exit $?
else
  echo "pre-push: python not found, attribution not checked" >&2
fi
if [ -x "$d/pre-push.local" ]; then printf '%%s\\n' "$input" | "$d/pre-push.local" "$@"; exit $?; fi
exit 0
""" % (MARK, FIND_PY)


def find_script():
    for rel in (SCRIPT, os.path.join("ci", SCRIPT)):
        p = os.path.join(HERE, rel)
        if os.path.isfile(p):
            return p
    sys.exit("install_hooks: %s not found next to this file" % SCRIPT)


def git(args, cwd):
    p = subprocess.run(["git"] + args, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    return p.returncode, p.stdout.decode("utf-8", "replace").strip()


def hooks_dir_for(tree=None, git_dir=None):
    """(hooks dir, note) for a working tree or a git dir; hooks dir None = skip."""
    if git_dir:
        return os.path.join(os.path.abspath(git_dir), "hooks"), ""
    rc, hp = git(["config", "core.hooksPath"], tree)
    if rc == 0 and hp:
        return None, "core.hooksPath=%s (tracked hooks dir, left alone)" % hp
    rc, out = git(["rev-parse", "--git-path", "hooks"], tree)
    if rc:
        return None, "not a git repository"
    return os.path.normpath(os.path.join(tree, out)), ""


def write(path, text, dry):
    if not dry:
        with open(path, "wb") as f:
            f.write(text.replace("\r\n", "\n").encode("utf-8"))
        try:
            os.chmod(path, 0o755)
        except OSError:
            pass


def is_ours(path):
    try:
        return MARK in open(path, encoding="utf-8", errors="replace").read(400)
    except OSError:
        return False


def install(hdir, dry):
    notes = []
    if not os.path.isdir(hdir) and not dry:
        os.makedirs(hdir)
    for name, text in (("commit-msg", COMMIT_MSG), ("pre-push", PRE_PUSH)):
        path = os.path.join(hdir, name)
        if os.path.isfile(path) and not is_ours(path):
            body = open(path, encoding="utf-8", errors="replace").read()
            if LEGACY_MARK in body:
                dest = path + ".legacy-no-cursor"
                notes.append("legacy Cursor hook saved as %s.legacy-no-cursor" % name)
            else:
                dest = path + ".local"
                notes.append("existing %s kept as %s.local (still runs)" % (name, name))
            if not os.path.exists(dest) and not dry:
                shutil.copyfile(path, dest)
                try:
                    os.chmod(dest, 0o755)
                except OSError:
                    pass
        write(path, text, dry)
    if not dry:
        shutil.copyfile(find_script(), os.path.join(hdir, SCRIPT))
    return notes


def uninstall(hdir, dry):
    notes = []
    for name in ("commit-msg", "pre-push"):
        path = os.path.join(hdir, name)
        if not is_ours(path):
            continue
        saved = [path + s for s in (".local", ".legacy-no-cursor") if os.path.isfile(path + s)]
        if not dry:
            os.remove(path)
            if saved:
                shutil.copyfile(saved[0], path)
                notes.append("restored %s from %s" % (name, os.path.basename(saved[0])))
    if not dry:
        for f in (SCRIPT,):
            p = os.path.join(hdir, f)
            if os.path.isfile(p):
                os.remove(p)
    return notes or ["removed"]


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("paths", nargs="*", help="working trees (default: the repo this file is in)")
    ap.add_argument("--git-dir", action="append", default=[], help="a git dir to install into")
    ap.add_argument("--all-mods", action="store_true", help="also every JERICHO/MODS/<mod> that is a git repo")
    ap.add_argument("--uninstall", action="store_true")
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args()

    trees = list(a.paths)
    rc, top = git(["rev-parse", "--show-toplevel"], HERE)
    if not trees and not a.git_dir and rc == 0:
        trees.append(top)
    if a.all_mods and rc == 0:
        mods = os.path.join(top, "JERICHO", "MODS")
        if os.path.isdir(mods):
            for m in sorted(os.listdir(mods)):
                if os.path.exists(os.path.join(mods, m, ".git")):
                    trees.append(os.path.join(mods, m))
        if top not in trees:
            trees.insert(0, top)

    status = 0
    for label, kw in [(t, {"tree": t}) for t in trees] + [(g, {"git_dir": g}) for g in a.git_dir]:
        hdir, note = hooks_dir_for(**kw)
        if hdir is None:
            print("skip   %s: %s" % (label, note))
            status |= 0 if note.startswith("core.hooksPath") else 1
            continue
        notes = (uninstall if a.uninstall else install)(hdir, a.dry_run)
        print("%-7s%s -> %s%s" % ("would" if a.dry_run else ("removed" if a.uninstall else "ok"),
                                  label, hdir, ("  [" + "; ".join(notes) + "]") if notes else ""))
    return status


if __name__ == "__main__":
    sys.exit(main())