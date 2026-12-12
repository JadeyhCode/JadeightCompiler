#!/usr/bin/env bash
# run_bundle_tests.sh — 可移植产物 .j8x 的端到端测试
# 覆盖：内嵌库按平台选择 / 缓存复用 / 无匹配构建 / 下载兜底 / 下载失败 / try-catch / 编译器告警
set -u
cd "$(dirname "$0")/../.."
ROOT="$(pwd)"
J8C="$ROOT/build/j8c"; J8RUN="$ROOT/build/j8run"
T="$(mktemp -d)"; PORT=$((20000 + RANDOM % 20000))
export XDG_CACHE_HOME="$T/cache"
SRV_PID=""
cleanup() { [ -n "$SRV_PID" ] && kill "$SRV_PID" 2>/dev/null; rm -rf "$T"; }
trap cleanup EXIT
pass=0; fail=0
ok()   { pass=$((pass+1)); printf '  ok   %s\n' "$1"; }
bad()  { fail=$((fail+1)); printf '  FAIL %s\n' "$1"; }

gcc -shared -fPIC -O2 -o "$T/libhello-linux.so" tests/bundle/hello.c || { echo "gcc 失败"; exit 2; }
cp "$T/libhello-linux.so" "$T/libhello-macos.dylib"

run() { "$J8RUN" "$1" --externs "$2" 2>"$T/err" | tail -n +2; }
expect() { # 名字 期望输出 命令...
    local name="$1" want="$2"; shift 2
    local got; got="$("$@" 2>/dev/null)"
    [ "$got" = "$want" ] && ok "$name" || { bad "$name（期望 '$want'，得到 '$got'）"; }
}

# 1) 内嵌库按平台选择（linux 命中，macos 那份不该被用）
"$J8C" tests/bundle/hello.j8 -o "$T/a.j8x" -O0 -emit-externs "$T/a.ext" \
    --bundle-lib hello=linux-x86_64:"$T/libhello-linux.so" \
    --bundle-lib hello=macos-arm64:"$T/libhello-macos.dylib" 2>"$T/w" || bad "打包"
expect "内嵌库按平台选中" "42" run "$T/a.j8x" "$T/a.ext"
grep -q "使用内嵌库 hello \[linux-x86_64\]" "$T/err" && ok "日志显示选中 linux 那份" || bad "日志未显示选中 linux"
expect "二次运行（缓存命中）" "42" run "$T/a.j8x" "$T/a.ext"

# 2) 编译器告警：不在 try 里 → 提示但照常出包
grep -q "不在 try/catch 中" "$T/w" && ok "编译器对未保护的 extern 告警" || bad "缺少编译器告警"
[ -s "$T/a.j8x" ] && ok "告警后仍生成产物" || bad "告警后没有产物"

# 3) 没有匹配平台构建、也没有 URL → 不可用；未捕获
"$J8C" tests/bundle/hello.j8 -o "$T/m.j8x" -O0 -emit-externs "$T/m.ext" \
    --bundle-lib hello=macos-arm64:"$T/libhello-macos.dylib" 2>/dev/null || bad "打包(仅 macos)"
"$J8RUN" "$T/m.j8x" --externs "$T/m.ext" >/dev/null 2>"$T/e2"
[ $? -ne 0 ] && grep -q "uncaught error" "$T/e2" && ok "库不可用且未捕获 → 非零退出 + uncaught" || bad "未捕获路径"

# 4) 同一个不可用场景，程序有 try → 接住
"$J8C" tests/bundle/hello_try.j8 -o "$T/mt.j8x" -O0 -emit-externs "$T/mt.ext" \
    --bundle-lib hello=macos-arm64:"$T/libhello-macos.dylib" 2>/dev/null || bad "打包(try)"
expect "try/catch 接住库不可用" "E" run "$T/mt.j8x" "$T/mt.ext"

# 5) 下载兜底：本地 HTTP 服务
mkdir -p "$T/srv" && cp "$T/libhello-linux.so" "$T/srv/"
python3 -m http.server "$PORT" --directory "$T/srv" >/dev/null 2>&1 & SRV_PID=$!
for _ in 1 2 3 4 5 6 7 8 9 10; do
    curl -fsS -o /dev/null "http://127.0.0.1:$PORT/" 2>/dev/null && break
    sleep 0.5
done
"$J8C" tests/bundle/hello.j8 -o "$T/u.j8x" -O0 -emit-externs "$T/u.ext" \
    --bundle-url hello=linux-x86_64:"http://127.0.0.1:$PORT/libhello-linux.so" 2>/dev/null || bad "打包(url)"
expect "下载兜底" "42" run "$T/u.j8x" "$T/u.ext"

# 6) 下载失败（服务停掉 + 清缓存）→ try 版本仍然接住
kill "$SRV_PID" 2>/dev/null; SRV_PID=""; sleep 0.5
rm -rf "$T/cache"
expect "下载失败 → try 接住" "E" run "$T/mt.j8x" "$T/mt.ext"   # mt 用 macos 内嵌，本来就不可用
"$J8C" tests/bundle/hello_try.j8 -o "$T/ut.j8x" -O0 -emit-externs "$T/ut.ext" \
    --bundle-url hello=linux-x86_64:"http://127.0.0.1:$PORT/libhello-linux.so" 2>/dev/null
expect "下载失败 → try 接住(纯 URL 产物)" "E" run "$T/ut.j8x" "$T/ut.ext"
"$J8RUN" "$T/ut.j8x" --externs "$T/ut.ext" >/dev/null 2>"$T/e6"
grep -q "下载失败" "$T/e6" && ok "日志记录了下载失败" || bad "日志没有下载失败"

echo
echo "===== bundle 测试：$pass 通过 / $fail 失败 ====="
[ "$fail" -eq 0 ] || exit 1
