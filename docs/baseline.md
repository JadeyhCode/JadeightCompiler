# AOT 后端重写基线（重写前冻结）

日期：2026-12-13 · 备份 tag：`pre-backend-rewrite-20261213-172410`（三个仓库）· 分支：`backup/pre-backend-rewrite`

## 性能基线（AOT -O2，交错多次取中位数）

| 场景 | J8 AOT | C -O3 | 比值 |
|---|---|---|---|
| 数组 | 1.71 ms | 1.77 ms | 0.97 ✅ |
| 打印 | 1.77 ms | 1.76 ms | 1.005 ✅ |
| LCG | 1.73 ns/轮 | 1.52–1.77 | 0.99 ✅ |
| xorshift | 2.82–2.84 ns/轮 | 2.58–2.60 | 1.10 ✅ |
| fib(32) 递归 | 18.3 ms | 10.2 ms | 1.7× |
| fib(32) 手写迭代 | 24.8 ms | 11.0 ms | 2.25× |

> 2026-12 复测（轮 240，C 兼容大改造后）：数组 1.78 vs 1.73 ms = **1.03**、打印 1.79 vs 1.75 = **1.03**、
> 迭代 fib 24.81 vs 11.15 = **2.23**。无实质回归（噪声 ±5%），4/5 场景仍 ≤1.1×。

## 测试基线（必须保持）

解释器 30/30、JIT 15/15、AOT 22、AOT battery 28/28、VM 自测 43/43、C VM 30/30 + 37/37、差分测试 300/300。

## 备份位置（独立于工作树）

- 本地裸仓库镜像：`/home/jadeth/jadeight-mirrors/{JadeightCompiler,Jadeight2ReWrite,JadeightPoject}.git`
  （含全部分支、标签与历史；`git clone /home/jadeth/jadeight-mirrors/JadeightCompiler.git` 即可恢复）
- 源码 tarball：`/home/jadeth/jadeight-pre-backend-20261213-172410.tar.gz`
- 远端 GitHub 推送待 token 更新（旧 `ghp_` token 已失效）。

## 回滚方法

```bash
cd <repo> && git checkout backup/pre-backend-rewrite   # 或 git reset --hard pre-backend-rewrite-20261213-172410
```
重写在新分支 `backend-rewrite` 上进行，master/main 保持基线不动。
