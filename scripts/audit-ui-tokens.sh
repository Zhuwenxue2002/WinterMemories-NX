#!/usr/bin/env bash
set -euo pipefail

# Gate 1: Zero hardcoded Color4{...} / Color4::from_hex(...) audit across controlled UI sources.
# All UI colors MUST live in semantic theme tokens (src/ui/Theme.hpp).

ROOT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT_DIR"

TARGET_FILES=()
for dir in "src/ui" "src/app"; do
    if [[ -d "$dir" ]]; then
        while IFS= read -r -d '' f; do
            # Theme.hpp is the single source of truth for palette token definitions.
            if [[ "$f" == "src/ui/Theme.hpp" ]]; then
                continue
            fi
            TARGET_FILES+=("$f")
        done < <(find "$dir" -type f \( -name '*.hpp' -o -name '*.h' -o -name '*.cpp' \) -print0 | sort -z)
    fi
done

if [[ ${#TARGET_FILES[@]} -eq 0 ]]; then
    echo "[WinterMemories] Gate 1 PASSED: 0 bare Color4 / from_hex literals (0 controlled UI scene files present yet)."
    exit 0
fi

echo "[WinterMemories] Gate 1: Auditing ${#TARGET_FILES[@]} controlled UI files for bare Color4 / from_hex..."

python3 - "${TARGET_FILES[@]}" <<'PY'
import pathlib, re, sys

color_re = re.compile(r'Color4\s*\{[^}]*\}|Color4::(?:from_hex|rgba)\s*\(')

def strip_comments(src: str) -> str:
    out = []
    i = 0
    n = len(src)
    while i < n:
        c = src[i]
        if c == '"' or c == "'":
            q = c
            out.append(c)
            i += 1
            while i < n:
                ch = src[i]
                out.append(ch)
                i += 1
                if ch == '\\' and i < n:
                    out.append(src[i])
                    i += 1
                elif ch == q or ch == '\n':
                    break
            continue
        if c == '/' and i + 1 < n and src[i + 1] == '/':
            i += 2
            while i < n and src[i] != '\n':
                i += 1
            continue
        if c == '/' and i + 1 < n and src[i + 1] == '*':
            i += 2
            while i + 1 < n and not (src[i] == '*' and src[i + 1] == '/'):
                if src[i] == '\n':
                    out.append('\n')
                i += 1
            i = min(n, i + 2)
            continue
        out.append(c)
        i += 1
    return ''.join(out)

violations = []
for arg in sys.argv[1:]:
    p = pathlib.Path(arg)
    raw = p.read_text(encoding='utf-8', errors='ignore')
    cleaned = strip_comments(raw)
    lines = raw.splitlines()
    for m in color_re.finditer(cleaned):
        lineno = cleaned.count('\n', 0, m.start()) + 1
        snippet = lines[lineno - 1].strip() if 1 <= lineno <= len(lines) else m.group(0)
        violations.append(f"{arg}:{lineno}: {snippet}")

if violations:
    sys.stderr.write(
        "[FAIL] Hardcoded Color4 literal(s) found in controlled UI files "
        "(must reference Theme.hpp tokens):\n"
    )
    for v in violations:
        sys.stderr.write(f"  {v}\n")
    sys.exit(1)
PY

echo "[WinterMemories] Gate 1 PASSED: 0 bare Color4 / from_hex literals across ${#TARGET_FILES[@]} audited UI files."
