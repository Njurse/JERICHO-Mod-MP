#!/usr/bin/env python3
"""Strip and detect AI coding-agent attribution in git commits.

One script serves three callers, so the rules live in one place:

  commit-msg hook   ai_attribution.py --commit-msg FILE
                    removes attribution lines from the message in place and
                    refuses a commit whose author/committer is an AI bot
  pre-push hook     ai_attribution.py --pre-push [remote url]   (stdin: pre-push lines)
                    scans only the commits being pushed
  CI / by hand      ai_attribution.py                  infer the push / PR range
                    ai_attribution.py <git-range>      scan that range
  tests             ai_attribution.py --strip          stdin -> stdout, stripped

Only commit metadata is read (author, committer, message), never diffs.
Only NEW commits are checked: a range is the commits a push or PR adds, and a
commit reachable from a SHA in ai_attribution_baseline.txt (next to this file)
is exempt, so history that already shipped never fails a later push.

Python 3.6+, standard library only.
"""
import os
import re
import subprocess
import sys

# --------------------------------------------------------------------------
# What counts as an AI agent
# --------------------------------------------------------------------------

# Names that are unambiguous enough to match as a bare word in a credit line
# or an identity.
_STRONG = (
    r"claude(?:[ _-]?code)?|anthropic|"
    r"cursor(?:[ _-]?(?:agent|bot|ai))?|cursoragent|"
    r"(?:github[ _-]?)?copilot(?:[ _-]?(?:swe[ _-]?agent|agent|chat|workspace))?|"
    r"openai|chat[ _-]?gpt|gpt-?[0-9][\w.-]*|codex(?:[ _-]?(?:cli|agent))?|"
    r"gemini(?:[ _-]?(?:cli|code[ _-]?assist))?|google[ _-]?(?:labs[ _-]?)?jules|"
    r"aider|devin[ _-]ai[ _-]integration|windsurf|codeium|"
    r"amazon[ _-]?q|codewhisperer|tabnine|sourcegraph|"
    r"replit(?:[ _-]?agent)?|lovable|openhands|all[ _-]?hands[ _-]?ai|"
    r"swe[ _-]?agent|grok|xai|x\.ai"
)

# Names that are also ordinary words or first names: only an AI when followed
# by a bot/agent/ai/code qualifier (or when the e-mail is an AI one).
_WEAK = (
    r"jules|cody|amp|continue(?:dev)?|cline|roo(?:[ _-]?code)?|roocode|"
    r"bolt(?:\.new)?|v0|devin|sweep|ampcode"
)
_QUAL = r"(?:\[bot\]|[ _-]?bot|[ _-]?agent|[ _-]?ai|[ _-]?code|[ _-]?assistant|[ _-]?swe|[ _-]?dev|[ _-]?integration)"

STRONG_RE = re.compile(r"(?<![\w])(?:" + _STRONG + r")(?![\w])", re.I)
WEAK_RE = re.compile(r"(?<![\w])(?:" + _WEAK + r")" + _QUAL + r"(?![\w])", re.I)

# Bot / vendor e-mail addresses and GitHub bot noreply identities.
_DOMAINS = (
    r"anthropic\.com|cursor\.com|cursor\.sh|openai\.com|aider\.chat|codeium\.com|"
    r"windsurf\.(?:com|ai)|tabnine\.com|sourcegraph\.com|ampcode\.com|replit\.com|"
    r"lovable\.dev|bolt\.new|x\.ai|all-hands\.dev|continue\.dev|cline\.bot|"
    r"roocode\.com|devin\.ai|cognition\.ai|cognition-labs\.com|jules\.google|"
    r"claude\.(?:ai|com)"
)
_BOT_LOCALS = (
    r"copilot(?:-swe-agent)?|claude|cursoragent|cursor|chatgpt-codex-connector|"
    r"codex|devin-ai-integration|google-labs-jules|gemini-code-assist|openhands|"
    r"swe-agent|aider|codeium|windsurf|sweep-ai|lovable-dev|bolt-new|v0|replit-agent|"
    r"grok|continue-agent|cline|roo-code"
)
EMAIL_RE = re.compile(
    r"@(?:[\w-]+\.)*(?:" + _DOMAINS + r")\b"
    r"|(?<![\w.-])(?:\d+\+)?(?:" + _BOT_LOCALS + r")(?:\[bot\])?@users\.noreply\.github\.com",
    re.I,
)

# Substrings that are never legitimate in a commit message, on any line.
ANYWHERE_RE = re.compile(
    r"cursor agent|cursoragent|cursor\[bot\]|cursor\.com|"
    r"claude\.ai/code|claude\.com/claude-code|noreply@anthropic\.com|"
    r"copilot-swe-agent|\+copilot@users\.noreply\.github\.com|"
    r"aider@aider\.chat|devin-ai-integration|chatgpt-codex-connector|"
    r"google-labs-jules|noreply@openai\.com",
    re.I,
)


def is_ai_person(value):
    """True if a name / 'Name <email>' / e-mail credits an AI agent."""
    return bool(
        STRONG_RE.search(value) or WEAK_RE.search(value) or EMAIL_RE.search(value)
    )


# Trailer keys (lower case).
#   PERSON: stripped when the value names an AI agent or bot address.
#   ALWAYS: stripped whatever the value says.
PERSON_KEYS = {
    "co-authored-by", "signed-off-by", "reviewed-by", "acked-by", "tested-by",
    "reported-by", "suggested-by", "helped-by", "authored-by", "committed-by",
    "co-developed-by", "created-by", "written-by", "made-by",
}
ALWAYS_KEYS = {
    "made-with", "ai-assisted", "ai-generated", "ai-assistance", "ai-co-author",
    "ai-tool", "ai-model", "assisted-by", "generated-by", "generated-with",
    "created-with", "claude-session", "claude-code-session", "cursor-session",
    "codex-session", "copilot-session",
}
TRAILER_RE = re.compile(r"^\s*([A-Za-z][A-Za-z0-9_-]*)\s*:\s*(.*?)\s*$")

_VERB = (
    r"generated|created|written|authored|made|built|produced|co-?written|assisted|"
    r"drafted|committed|implemented|coded|developed|powered"
)
_GENERIC_AI = (
    r"(?:an?\s+)?(?:ai|a\.i\.|llm|artificial intelligence|coding (?:agent|assistant)|"
    r"ai (?:assistant|agent|tool|model)|ai[- ]powered \w+)"
)
GENERATED_RE = re.compile(
    r"^[\W_]*(?:" + _VERB + r")\s+(?:with|by|using|via)\s+(?:the\s+)?\[?(?:"
    + _STRONG + r"|(?:" + _WEAK + r")" + _QUAL + r"|" + _GENERIC_AI + r")(?![\w])",
    re.I,
)
AIDER_PREFIX_RE = re.compile(r"^aider:\s*", re.I)


def classify_line(line, first):
    """Return a reason string if this message line must go, else None."""
    text = line.rstrip("\r\n")
    if text.lstrip().startswith("#"):  # git's own comment lines
        return None
    if first and AIDER_PREFIX_RE.match(text):
        return "aider: subject prefix"
    m = TRAILER_RE.match(text)
    if m:
        key, value = m.group(1).lower(), m.group(2)
        if key in ALWAYS_KEYS:
            return key + " trailer"
        if key in PERSON_KEYS and is_ai_person(value):
            return key + " trailer naming an AI agent"
    if GENERATED_RE.match(text):
        return "generated-by line"
    if ANYWHERE_RE.search(text):
        return "AI agent address or link"
    return None


def strip_message(message):
    """Return (clean message, [(removed line, reason), ...])."""
    out, removed = [], []
    for i, line in enumerate(message.splitlines(True)):
        reason = classify_line(line, i == 0)
        if reason is None:
            out.append(line)
        elif reason == "aider: subject prefix":
            removed.append((line.rstrip("\r\n"), reason))
            out.append(AIDER_PREFIX_RE.sub("", line, count=1))
        else:
            removed.append((line.rstrip("\r\n"), reason))
    if not removed:
        return message, []
    # Dropping a trailer block leaves a blank line behind: trim the tail.
    while out and not out[-1].strip():
        out.pop()
    clean = "".join(out)
    if clean and not clean.endswith("\n"):
        clean += "\n"
    return clean, removed


def identity_problem(name, email):
    ident = "%s <%s>" % (name, email)
    return ident if is_ai_person(ident) else None


# --------------------------------------------------------------------------
# git plumbing
# --------------------------------------------------------------------------

ZERO = "0" * 40


def git(*args, check=False):
    p = subprocess.run(
        ("git",) + args, stdout=subprocess.PIPE, stderr=subprocess.PIPE
    )
    out = p.stdout.decode("utf-8", "replace")
    if check and p.returncode:
        raise RuntimeError(p.stderr.decode("utf-8", "replace"))
    return p.returncode, out


def have(rev):
    return git("rev-parse", "--verify", "-q", rev + "^{commit}")[0] == 0


def baseline_shas():
    here = os.path.dirname(os.path.abspath(__file__))
    path = os.path.join(here, "ai_attribution_baseline.txt")
    shas = []
    if os.path.isfile(path):
        for raw in open(path, encoding="utf-8"):
            s = raw.split("#", 1)[0].strip()
            if s and have(s):
                shas.append(s)
    return shas


def rev_list(spec):
    """Commits named by spec (a range, or one revision), minus the baseline."""
    spec = list(spec) if isinstance(spec, (list, tuple)) else [spec]
    base = baseline_shas()
    args = ["rev-list"] + spec
    if base:
        args += ["--not"] + base
    rc, out = git(*args)
    return out.split() if rc == 0 else []


def scan_commit(sha):
    rc, out = git("log", "-1", "--format=%an%x00%ae%x00%cn%x00%ce%x00%B", sha)
    an, ae, cn, ce, body = (out.split("\x00", 4) + [""] * 5)[:5]
    problems = []
    for label, n, e in (("author", an, ae), ("committer", cn, ce)):
        bad = identity_problem(n, e)
        if bad:
            problems.append("%s identity is an AI agent: %s" % (label, bad))
    for line, reason in strip_message(body)[1]:
        problems.append("%s: %s" % (reason, line))
    return problems


def scan(shas):
    failed = 0
    for sha in shas:
        problems = scan_commit(sha)
        if problems:
            failed += 1
            sys.stderr.write("DISALLOWED AI ATTRIBUTION in commit %s\n" % sha)
            for p in problems:
                sys.stderr.write("  - %s\n" % p)
    if failed:
        sys.stderr.write(
            "\n%d commit(s) credit an AI coding agent. Remove the attribution "
            "before pushing: `git commit --amend` or reword (the commit-msg hook, "
            "tools/install_hooks.py, strips it for you). Already-published "
            "history is never rewritten and is exempt via the baseline file.\n"
            % failed
        )
        return 1
    return 0


def infer_ci_range():
    import json

    event = os.environ.get("GITHUB_EVENT_NAME", "")
    path = os.environ.get("GITHUB_EVENT_PATH", "")
    data = json.load(open(path)) if path and os.path.isfile(path) else {}
    default = "origin/main" if have("origin/main") else None
    if event == "pull_request":
        pr = data["pull_request"]
        return "%s..%s" % (pr["base"]["sha"], pr["head"]["sha"])
    if event == "push":
        before, after = data.get("before", ZERO), data.get("after", "HEAD")
        if after == ZERO:
            return None  # branch deletion
        if before != ZERO and have(before):
            return "%s..%s" % (before, after)
        # new branch, new tag or a force-push: what is not on the default branch
        return "%s..%s" % (default, after) if default else after
    return "%s..HEAD" % default if default else "HEAD"


def scan_pre_push(remote):
    failed = 0
    for raw in sys.stdin:
        parts = raw.split()
        if len(parts) < 4:
            continue
        _ref, local_sha, _rref, remote_sha = parts[:4]
        if local_sha == ZERO:
            continue
        if remote_sha != ZERO and have(remote_sha):
            spec = ["%s..%s" % (remote_sha, local_sha)]
        else:
            # new ref: commits no remote-tracking branch of this remote has
            spec = [local_sha, "--not", "--remotes=%s" % remote if remote else "--remotes"]
        failed |= scan(rev_list(spec))
    return failed


def commit_msg_hook(path):
    env = os.environ
    rc, an = git("var", "GIT_AUTHOR_IDENT")
    rc, cn = git("var", "GIT_COMMITTER_IDENT")
    bad = []
    for label, ident in (("author", an.strip()), ("committer", cn.strip())):
        name = re.sub(r"\s*<.*$", "", ident)
        m = re.search(r"<([^>]*)>", ident)
        p = identity_problem(env.get("GIT_%s_NAME" % label.upper(), name),
                             env.get("GIT_%s_EMAIL" % label.upper(), m.group(1) if m else ""))
        if p:
            bad.append("%s identity is an AI agent: %s" % (label, p))
    if bad:
        sys.stderr.write("commit-msg: refusing the commit.\n  - " + "\n  - ".join(bad) + "\n"
                         "Set user.name / user.email to the real author.\n")
        return 1
    with open(path, encoding="utf-8", errors="surrogateescape", newline="") as f:
        msg = f.read()
    clean, removed = strip_message(msg)
    if removed:
        with open(path, "w", encoding="utf-8", errors="surrogateescape", newline="") as f:
            f.write(clean)
        for line, reason in removed:
            sys.stderr.write("commit-msg: removed %s: %s\n" % (reason, line))
    return 0


USAGE = __doc__


def main(argv):
    if argv[:1] in (["-h"], ["--help"]):
        sys.stdout.write(USAGE)
        return 0
    if argv[:1] == ["--commit-msg"]:
        if len(argv) < 2:
            sys.stderr.write("missing message file\n")
            return 1
        return commit_msg_hook(argv[1])
    if argv[:1] == ["--pre-push"]:
        return scan_pre_push(argv[1] if len(argv) > 1 else "")
    if argv[:1] == ["--strip"]:
        sys.stdin.reconfigure(encoding="utf-8", errors="surrogateescape")
        sys.stdout.reconfigure(encoding="utf-8", errors="surrogateescape")
        sys.stdout.write(strip_message(sys.stdin.read())[0])
        return 0
    if argv:
        return scan(rev_list(argv[0]))
    rng = infer_ci_range()
    return scan(rev_list(rng)) if rng else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))