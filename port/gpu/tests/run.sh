#!/bin/bash
# run.sh [SHADER.bin...] - builds and runs the translator's self test, the
# texture tests and the interpreter tests, then translates any shader files
# given (VEGAS_DUMP_SHADERS output). With DXC=/path/to/dxc (the DirectX
# shader compiler; its Linux build works) each translation is also compiled.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="${TMPDIR:-/tmp}/vegaslink_xenos_translate"
${CXX:-clang++} -std=c++20 -O1 -Wall -Wextra "$HERE/../xenos_shader.cpp" "$HERE/translate.cpp" -o "$OUT"
"$OUT" --self-test | head -1
${CXX:-clang++} -std=c++20 -O1 -Wall -Wextra "$HERE/../xenos_texture.cpp" "$HERE/texture_test.cpp" -o "$OUT.tex"
"$OUT.tex"
${CXX:-clang++} -std=c++20 -O1 -Wall -Wextra "$HERE/../xenos_shader.cpp" "$HERE/../xenos_interp.cpp" "$HERE/interp_test.cpp" -o "$OUT.interp"
"$OUT.interp"
failed=0
for f in "$@"; do
  if [ -n "${DXC:-}" ]; then
    case "$(basename "$f")" in ps_*) prof=ps_6_0 ;; *) prof=vs_6_0 ;; esac
    "$OUT" "$f" | tail -n +2 > "$OUT.hlsl"
    if "$DXC" -T $prof -E main "$OUT.hlsl" -Fo "$OUT.dxil" > "$OUT.log" 2>&1; then echo "$(basename "$f"): compiles"
    else echo "$(basename "$f"): doesn't compile"; head -5 "$OUT.log"; failed=1; fi
  else
    "$OUT" "$f"
  fi
done
exit $failed
