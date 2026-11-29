# Arabic Shaping, BiDi/RTL, Tag Protection & Font Engineering

## 1. Intelligent Font Handling

### If the User Provided a Custom Font (`.ttf` / `.otf`)
1. **Inspect & Verify:** Inspect its format, font properties, Arabic coverage, and license from the file, accompanying materials, and provenance.
2. **Visual Preference Only:** Treat a user-supplied font as a visual preference, **not** proof of engine compatibility. Test it inside the game before adopting it.
3. **Do Not Assume Completeness:** Never assume a font supports Arabic joining, contextual forms, or all required symbols.
4. **Remediation Options:** If glyphs or forms are missing, evaluate: fallback font for symbols, SDF/MSDF/bitmap atlas generation, tile conversion, or permitted internal merging/modification.
5. **Clear Rejection & Alternative:** If unsuitable or unusable, explain the issue in plain Arabic and propose a close alternative—never silently replace it.
6. **Responsibility & Licensing:** A license not embedded inside the font binary is not automatically absent; check accompanying files/source and never invent redistribution permission. **The user is solely responsible for their chosen font and its usage/distribution rights.**

### If No Font Was Provided (Default Selection)
- Select a clear, readable, openly licensed Arabic font matching the game's art style and text sizes (e.g., **Tajawal** under **SIL Open Font License 1.1**; pixel Arabic font for pixel-art games, clean sans/serif typography for modern UI).
- Decide technical details (`SDF`, `MSDF` via `msdf-atlas-gen`, bitmap atlas, tile format) yourself from engine evidence—do not ask the user to choose font technologies.
- Never extract a font from another game and redistribute it without verified rights.

---

## 2. Font Merging & Presentation Forms-B Engineering (`scripts/arabic_font_merger.py`)

### The Critical Isolated Presentation Forms-B Bug
- Many Arabic fonts map isolated glyphs only to `U+0621..U+064A` and **omit** the 36 isolated codepoints in `U+FE80..U+FEF1` emitted by `arabic_reshaper`.
- **Mandatory Fix:** Iterate `arabic_reshaper.letters.LETTERS_ARABIC` `(isolated, initial, medial, final)`: whenever `isolated` (`U+FE80..U+FEF1`) is absent from `ar_cmap`, map `ord(isolated)` to `ar_cmap[ord(base_ch)]`.
- Include all Arabic Unicode blocks:
  - `0x0600..0x06FF` (Arabic)
  - `0x0750..0x077F` (Arabic Supplement)
  - `0x08A0..0x08FF` (Arabic Extended-A)
  - `0xFB50..0xFDFF` (Arabic Presentation Forms-A)
  - `0xFE70..0xFEFF` (Arabic Presentation Forms-B)

### Proportional Scaling, Metrics & Atlas Settings
- Scale Arabic glyph outlines and `hmtx` horizontal metrics (`advance`, `lsb = new_glyph.xMin`) proportionally to match the target font's `unitsPerEm`:
  `scale = (base_upm / float(arabic_upm)) * 1.15` (adjust `scale_factor` per visual test).
- Recalculate glyph bounds (`new_glyph.recalcBounds(base_glyf)`), update `maxp.numGlyphs`, and populate all Unicode `cmap` subtables (skipping `cp > 0xFFFF` on format-4 tables).
- Preserve all original Latin, numeric, and symbol glyphs (or link a verified fallback).
- For Unity `TMP_FontAsset`: enable `m_IsMultiAtlasTexturesEnabled = 1` on static font assets or link `m_FallbackFontAssetTable`.
- For SDF/MSDF atlases: use `msdf-atlas-gen` (`https://github.com/Chlumsky/msdf-atlas-gen/releases`).

### Mandatory FreeType Validation (`verify_merged_font_with_freetype`)
- Validate `0` missing glyphs using `freetype-py` (`face.get_char_index(ord(ch)) != 0` and `face.load_glyph(gidx, freetype.FT_LOAD_RENDER)`) across:
  - All isolated, initial, medial, and final contextual forms (`ch` and `ch + beh + ch + beh + ch`).
  - Hamzas (`أ إ آ ؤ ئ ء`).
  - Lam-alef ligatures (`لا لأ لإ لآ` standalone and connected `بلا بلأ بلإ بلآ`).
  - Arabic punctuation (`، ؛ ؟ ٪`), numerals, Latin (`ABC`, `123`), and symbols (`$100%`).
- Visually inspect size, spacing, baseline, advance, bearings, clipping, and dot legibility in-game. A valid `.ttf` or successful atlas build alone does **not** prove correct rendering.

---

## 3. Token-Safe Arabic Reshaping & BiDi (`scripts/safe_arabic_shaper.py`)

1. **Logical vs. Display Separation:** Always store logical Unicode Arabic (`logical_ar`) separately from shaped/visual display Arabic (`display_ar`). Never double-process text and never naively reverse strings.
2. **Native Shaping vs. Preprocessing:**
   - If the engine natively shapes Arabic & RTL (e.g., Godot `TextServer` with HarfBuzz/ICU, Unreal Slate with HarfBuzz, or XML/SRT with native RTL), keep `logical_ar` unshaped.
   - If the engine renders LTR without HarfBuzz (e.g., Unity `TextMeshPro` with `m_isRightToLeft = 0`), preprocess with `safe_arabic_shaper.py`:
3. **Token & Tag Protection (`U+05D0..U+05EA` Sentinels):**
   - Match `{...}` placeholders (including nested braces) and `<...>` rich-text tags with `TOKEN_RE = re.compile(r"(\{[^{}]*(?:\{[^{}]*\}[^{}]*)*\}|<[^>]+>)")`.
   - Replace each token with a strong-RTL sentinel `chr(0x05D0 + idx)` **before** calling `RESHAPER.reshape(protected)` (`delete_harakat=False, support_ligatures=True`) and `get_display(reshaped, base_dir="R")`, then restore original tokens. This prevents BiDi from reversing braces or variable names.
4. **SmartFormat Plural Shaping:**
   - Match `^\{([a-zA-Z0-9_]+):plural:([^|{}]+)\|([^{}]+)\}$` and shape each inner choice (`c1`, `c2`) individually before restoring the outer `{var:plural:...}` token.
5. **Word-Boundary Wrapping Before BiDi:**
   - For multi-line paragraphs in LTR renderers, protect tokens with `__TOK{idx}__`, wrap at natural word boundaries (`textwrap.wrap(..., width=wrap_width, break_long_words=False, break_on_hyphens=False)`), restore tokens, then call `shape_line()` on each wrapped line so lines display top-to-bottom in the correct reading order.
