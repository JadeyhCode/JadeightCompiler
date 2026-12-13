#!/usr/bin/env bash
# run_targets_tests.sh — 模块级构建指令（#targets / #portable）测试
set -u
cd "$(dirname "$0")/../.."
J8C=build/j8c
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
pass=0; fail=0
ck() { if eval "$2"; then pass=$((pass+1)); else echo "FAIL: $1"; fail=$((fail+1)); fi; }

cat > "$TMP/a.j8" <<'SRC'
#targets linux-x86_64, windows-x86_64
#portable bc
void main() { print(42); }
SRC
(cd "$TMP" && "$OLDPWD/$J8C" a.j8 >/dev/null 2>&1)
ck "linux AOT 产物存在" "[ -x '$TMP/a-linux-x86_64' ]"
ck "linux AOT 输出正确" "[ \"\$(\$TMP/a-linux-x86_64)\" = 42 ]"
ck "可移植 bc 存在" "[ -s '$TMP/a.bc' ]"
ck "windows 交叉目标文件" "file '$TMP/a-windows-x86_64.o' | grep -q COFF"

cat > "$TMP/b.j8" <<'SRC'
#targets amiga-68k
void main() {}
SRC
(cd "$TMP" && "$OLDPWD/$J8C" b.j8 >/dev/null 2>&1); rc=$?
ck "未知平台报错" "[ $rc -ne 0 ]"

cat > "$TMP/c.j8" <<'SRC'
#portable none
void main() {}
SRC
(cd "$TMP" && "$OLDPWD/$J8C" c.j8 >/dev/null 2>&1); rc=$?
ck "portable none 无目标报错" "[ $rc -ne 0 ]"

echo "===== 模块目标测试：$pass 通过 / $fail 失败 ====="
[ $fail -eq 0 ]
