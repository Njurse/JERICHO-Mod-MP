# AI-agent attribution rules

Commits in this repository must not credit an AI coding agent (Claude, Cursor, Copilot,
Codex, Gemini/Jules, Aider, Devin, Windsurf, Cline, Roo, Continue, Amazon Q, Tabnine,
Cody/Amp, Replit, Bolt/v0/Lovable, Grok, OpenHands, SWE-agent, ...): no `Co-Authored-By`,
`Claude-Session`, `Made-with:`, `AI-Assisted:` or `Generated with ...` lines, and no bot
as author or committer.

- `ai_attribution.py` holds the rules (same file as the core JERICHO repo).
- **CI:** `.github/workflows/ai-attribution.yml` (jobs `ai-attribution` and the alias
  `no-cursor-attribution`) scans only the commits a push or PR adds. Commits reachable from
  a SHA in `ai_attribution_baseline.txt` are exempt, so shipped history never fails and is
  never rewritten.
- **Local hooks:** `python .github/ai-attribution/install_hooks.py` installs a `commit-msg`
  hook that strips those lines and a `pre-push` hook that checks the push (Windows and
  Linux; only `.git/hooks` is written). Or `git config core.hooksPath .github/ai-attribution/githooks`.
