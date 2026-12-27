#!/usr/bin/env bash
# run_cross_objects.sh — 四个目标的 AOT 目标文件格式验证
# linux-x86_64 / windows-x86_64 / linux-arm64 / windows-arm64 各产出正确格式的 .o
set -u
cd "$(dirname "$0")/../.."
J8C="${J8C:-build/j8c}"
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
cat > "$TMP/a.j8" <<'SRC'
u32 add(u32 a, u32 b) { return a + b; }
void main() { print(add(40, 2)); }
SRC
pass=0; fail=0
ck() { if eval "$2"; then pass=$((pass+1)); else echo "FAIL: $1"; fail=$((fail+1)); fi; }
"$J8C" "$TMP/a.j8" -c -target linux-x86_64 -o "$TMP/lx" >/dev/null 2>&1
ck "linux-x86_64 ELF" "file '$TMP/lx.o' | grep -q 'ELF 64-bit.*x86-64'"
"$J8C" "$TMP/a.j8" -c -target windows-x86_64 -o "$TMP/wx" >/dev/null 2>&1
ck "windows-x86_64 COFF" "file '$TMP/wx.o' | grep -q 'Intel amd64 COFF'"
"$J8C" "$TMP/a.j8" -c -target linux-arm64 -o "$TMP/la" >/dev/null 2>&1
ck "linux-arm64 ELF" "file '$TMP/la.o' | grep -q 'ELF 64-bit.*ARM aarch64'"
"$J8C" "$TMP/a.j8" -c -target windows-arm64 -o "$TMP/wa" >/dev/null 2>&1
ck "windows-arm64 COFF" "file '$TMP/wa.o' | grep -q 'Aarch64 COFF'"
echo "===== 四目标目标文件：$pass 通过 / $fail 失败 ====="
[ "$fail" -eq 0 ]
