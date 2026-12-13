#!/usr/bin/env bash
# run_tests.sh — J8 编译器回归测试
# 用法: tests/run_tests.sh [--no-rebuild]
# 每个 tests/t*.j8在 -O0 与 -O2 下编译运行，
# 输出与同名 .expected 逐行比对；任何差异即失败。
# 注意：-O2 为实验性/不稳定优化级别（见 README「已知问题」），-O0 为可信基线。
set -u

cd "$(dirname "$0")/.."
ROOT="$(pwd)"
BUILD="${BUILD_DIR:-$ROOT/build}"
J8C="$BUILD/j8c"
J8RUN="$BUILD/j8run"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

if [ ! -x "$J8C" ] || [ ! -x "$J8RUN" ]; then
    echo "构建 j8c/j8run ..."
    cmake -S . -B "$BUILD" -DCMAKE_BUILD_TYPE=Release >/dev/null
    cmake --build "$BUILD" --target j8c j8run >/dev/null || { echo "构建失败"; exit 2; }
fi

pass=0
fail=0
failed=()

# 多文件编译用例：tests/multifile/<name>/ 下有 *.j8（按文件名排序拼接，最后一个通常是 main）
for mdir in tests/multifile/*/; do
    [ -d "$mdir" ] || continue
    base="$(basename "$mdir")"
    exp="tests/multifile/$base.expected"
    [ -f "$exp" ] || continue
    srcs=$(ls "$mdir"*.j8 2>/dev/null | sort | tr '\n' ' ')
    [ -n "$srcs" ] || continue
    for opt in 0 2; do
        if ! timeout 30 "$J8C" $srcs -o "$TMP/mf_$base.bc" -O$opt 2>"$TMP/err"; then
            echo "FAIL multifile/$base -O$opt：编译失败"
            head -3 "$TMP/err"
            fail=$((fail + 1)); failed+=("mf/$base -O$opt(编译)")
            continue
        fi
        if timeout 30 "$J8RUN" "$TMP/mf_$base.bc" 2>/dev/null | tail -n +2 | diff -q - "$exp" >/dev/null; then
            pass=$((pass + 1))
        else
            echo "FAIL multifile/$base -O$opt：输出不符"
            fail=$((fail + 1)); failed+=("mf/$base -O$opt(输出)")
        fi
    done
done

for src in tests/*.j8; do
    [ -f "$src" ] || continue
    base="$(basename "$src" .j8)"
    exp="tests/$base.expected"
    if [ ! -f "$exp" ]; then
        echo "SKIP $base（无 $exp）"
        continue
    fi
    for opt in 0 2; do
        if ! timeout 30 "$J8C" "$src" -o "$TMP/$base.bc" -O$opt 2>"$TMP/err"; then
            echo "FAIL $base -O$opt：编译失败"
            head -3 "$TMP/err"
            fail=$((fail + 1)); failed+=("$base -O$opt(编译)")
            continue
        fi
        # 约定：存在 tests/$base.threads 时，其内容作为 j8run 的 --threads 参数（多线程测试）
        run_args=()
        if [ -f "tests/$base.threads" ]; then
            run_args+=(--threads "$(head -1 "tests/$base.threads")")
        fi
        if ! timeout 120 "$J8RUN" "$TMP/$base.bc" "${run_args[@]}" 2>"$TMP/err" | tail -n +2 > "$TMP/out"; then
            echo "FAIL $base -O$opt：运行失败"
            head -3 "$TMP/err"
            fail=$((fail + 1)); failed+=("$base -O$opt(运行)")
            continue
        fi
        if diff -q "$TMP/out" "$exp" >/dev/null; then
            pass=$((pass + 1))
        else
            echo "FAIL $base -O$opt：输出不一致（diff 前 8 行）"
            diff "$TMP/out" "$exp" | head -8
            fail=$((fail + 1)); failed+=("$base -O$opt(输出)")
        fi
    done
done

echo
# 符号索引/重命名工具
if [ -x tests/index/run_index_tests.sh ]; then
    if out=$(tests/index/run_index_tests.sh 2>&1); then
        echo "$out"
        n_idx=$(echo "$out" | sed -n 's/.*index: \([0-9]*\) 通过.*/\1/p')
        pass=$((pass + ${n_idx:-0}))
    else
        echo "$out"
        n_idx=$(echo "$out" | sed -n 's/.*index: [0-9]* 通过 \/ \([0-9]*\) 失败.*/\1/p')
        fail=$((fail + ${n_idx:-1}))
        failed+=("index")
    fi
fi

echo "===== 结果：$pass 通过 / $fail 失败 ====="
if [ "$fail" -gt 0 ]; then
    printf '失败项：%s\n' "${failed[@]}"
    exit 1
fi
exit 0
