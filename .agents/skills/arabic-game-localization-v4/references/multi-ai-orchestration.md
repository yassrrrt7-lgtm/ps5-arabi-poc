# Multi-AI Orchestration Protocol (Planner + Executor)

Use this protocol when the user selects **Multi-AI Architecture** in Step 3 of onboarding.

---

## 1. Role Separation

| Role | Responsibility | Typical Profile |
| :--- | :--- | :--- |
| **Planner / Architect AI** | Analyzes discovery evidence, separates confirmed facts from hypotheses, discusses only consequential decisions with the user, designs the game-specific localization plan & glossary, and reviews key milestones | High-reasoning model (e.g., Claude Opus 5.5, ChatGPT Sol 6.1, Gemini 4 Argon — user-dependent) |
| **Executor / Translator AI** | Runs read-only discovery, creates workspace & backups, extracts inventories, performs batch translations in UTF-8, runs shaping/font/patch scripts, and executes QA tests | Fast agentic model with file & shell tool access (e.g., Gemini Flash) |

---

## 2. Read-Only Discovery Handoff (When Planner Lacks File Access)

1. The Executor runs `scripts/game_scanner.py` (read-only, zero edits) and writes a concise discovery report (`reports/discovery_report.md`) containing:
   - Engine & exact version, architecture, runtime (`Mono`/`IL2CPP`/`Pak`/`IoStore`/`VM`/`YYC`), localization system & file paths, existing languages, approximate string counts per table, text/font rendering system, archive formats, any prior localization/progress files, and game build ID.
   - Confirmed facts strictly separated from hypotheses.
   - Do **not** start translation during this step.
2. The user passes `reports/discovery_report.md` (and optional font) to the Planner.
3. The Planner discusses **only consequential decisions** with the user:
   - Adding a new locale vs. replacing an existing language slot.
   - Font choice (user-supplied vs. default OFL font).
   - Native shaping vs. preprocessing (`arabic_reshaper` + `python-bidi`).
   - Scope (UI, dialogue, graphical textures/posters, subtitles).

---

## 3. Standardized Handoff Files (`workspace/`)

All state must live in UTF-8 files so any Executor or replacement model can resume seamlessly if quota is exhausted:
- `localization_plan.json`: Machine-readable game-specific execution plan containing confirmed facts, hypotheses to verify, chosen routing method, strict prohibitions (no touching originals before backup, no unauthorized plugin loaders, no DRM bypass, no touching saves), numbered phases with verifiable exit criteria, and stop/escalation conditions.
- `glossary.json`: Approved terminology, character names, gender/tone notes, and fixed translations.
- `batch_tasks/`: Coherent contextual translation batches (`batch_001.json`, `batch_002.json`, ...) with stable IDs, context/speaker, source text, `logical_ar`, `display_ar`, and status.
- `progress.md`: Current phase, completed batches, last verified `SHA-256` state, remaining work, and next exact action.
- `reports/`: Verification checklists, FreeType glyph audit, and coverage reports.

---

## 4. Mandatory Escalation Checkpoints (Executor -> Planner)

The Executor must **stop and escalate** to the Planner **only** when:
1. **Rendering Proof Failure:** In-game Arabic rendering proof fails (disconnected letters, reversed text, missing-glyph boxes) after **2 distinct approaches**.
2. **Plan Contradiction:** Discovery reveals encryption, unexpected binary/archive format, or a game update that changed target file hashes.
3. **Editorial Sample Review:** A representative 50–100 line sample across distinct scenes is ready for tone/glossary review.
4. **Final Package Review:** Before final release packaging.

**Escalation Payload Rule:** Transfer **only** `progress.md` + a concise summary + the exact error/screenshot—never dump the entire conversation history.
