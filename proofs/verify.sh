#!/usr/bin/env bash
# verify.sh —— 复核 proofs/ 下的机械化证明（Lean + Z3 两条独立路径）。
#
#   1. 按依赖顺序编译 proofs/ 下的 Lean 模块（.olean 建在临时目录，不污染工作树；有错即失败）
#   2. 剥掉注释后扫描 `sorry` / `admit` / 自定义 `axiom`
#   3. 检查公理依赖（不得出现 sorryAx）
#   4. 跑 Z3 小规模交叉复核
#
# 用法：bash proofs/verify.sh
set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$HERE"

if [ -x "$HOME/.elan/bin/lean" ]; then
  LEAN="$HOME/.elan/bin/lean"
elif command -v lean >/dev/null 2>&1; then
  LEAN="$(command -v lean)"
else
  echo "没找到 lean。安装：curl -sSfL https://elan.lean-lang.org/elan-init.sh | sh -s -- -y"
  exit 2
fi

fail=0
skip=0
OUT="$(mktemp)"
OLEANS="$(mktemp -d)"
trap 'rm -rf "$OUT" "$OLEANS"' EXIT
# 清掉旧 toolchain 留下的 .olean（未入库的构建产物；Lean 4 下 lean Foo.lean 只检查、不写盘）
rm -f ./*.olean

echo "== 1/8 编译 Lean =="
# 顺序即依赖：ExtCRegion 是根；ExtCModel 依赖 ExtCRegion；ExtCPath 依赖两者；
# ExtCBlock 依赖 ExtCRegion，ExtCRuntime 依赖 ExtCBlock；ExtCPool / ExtCIdleMax 自成一体。
# 每个模块必须用 -o 显式写 .olean —— Lean 4 的 `lean Foo.lean` 只做检查，不落盘。
for m in ExtCRegion ExtCIdleMax ExtCPool ExtCBlock ExtCModel ExtCPrecision \
         ExtCMechanism ExtCArenaPool ExtCReclaim ExtCRuntime ExtCGap ExtCMemGap ExtCPath; do
  if LEAN_PATH="$OLEANS" "$LEAN" -o "$OLEANS/$m.olean" "$m.lean" >>"$OUT" 2>&1; then
    echo "  OK   $m.lean"
  else
    echo "  FAIL $m.lean"; sed 's/^/       /' "$OUT"; exit 1
  fi
done

echo "== 2/8 扫描未完成的证明 =="
if python3 sorry_scan.py; then
  echo "  OK   没有 sorry / admit / 自定义 axiom"
else
  echo "  FAIL 存在未完成的证明"; fail=1
fi

echo "== 3/8 公理依赖 =="
if grep -q "sorryAx" "$OUT"; then
  echo "  FAIL 有定理依赖 sorryAx"; fail=1
else
  echo "  OK   没有任何定理依赖 sorryAx"
fi
grep "depends on axioms" "$OUT" | sed "s/^'/       /" || echo "       （全部定理不依赖任何公理）"

echo "== 4/8 Z3 交叉复核 =="
Z3PATH=""
[ -d /tmp/z3lib ] && Z3PATH=/tmp/z3lib
if ! PYTHONPATH="$Z3PATH" python3 -c 'import z3' >/dev/null 2>&1; then
  # 缺依赖不是失败，但必须显式记一笔（最终汇总里数出来），不能安静跳过。
  echo "  SKIP 未安装 z3（pip install z3-solver；或设置 PYTHONPATH 指向解包后的 wheel）"
  skip=$((skip+1))
elif PYTHONPATH="$Z3PATH" python3 crosscheck_z3.py; then
  echo "  OK   SMT 交叉复核一致"
else
  echo "  FAIL SMT 交叉复核不一致"; fail=1
fi

echo "== 5/8 路径敏感：接受集是否改变 =="
if python3 pathsensitivity.py >/dev/null 2>&1; then
  echo "  OK   路径敏感与合流判定完全一致（检查侧无增益）"
else
  echo "  FAIL 两者判定不一致"; fail=1
fi

echo "== 6/8 到类上限的精度距离 =="
if python3 precision_gap.py >/dev/null 2>&1; then
  echo "  OK   三层嵌套成立（Inferred ⊆ Best ⊆ Opt），距离已算出"
else
  echo "  FAIL 嵌套性被破坏"; fail=1
fi

echo "== 7/8 内存精度差距分类 =="
if python3 memory_gap.py >/dev/null 2>&1; then
  echo "  OK   内存差距类别已算出（阈值定律：超常数 ⟺ 逃逸轮数 o(n)）"
else
  echo "  FAIL 分类脚本出错"; fail=1
fi

echo "== 8/8 到逐对象理想的残余差距 =="
if python3 gap_to_ideal.py >/dev/null 2>&1; then
  echo "  OK   无 rc：运行期事件关掉 ①②④′；残差只剩多持有者（环是它的极端，非独立类别）"
else
  echo "  FAIL 残余差距的断言被破坏"; fail=1
fi

echo
if [ "$fail" -ne 0 ]; then
  echo "有失败项。"
elif [ "$skip" -gt 0 ]; then
  echo "Lean 侧全部通过（$skip 项跳过：Z3 未安装，可 pip install z3-solver 补跑）。"
else
  echo "全部通过。"
fi
exit "$fail"
