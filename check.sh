#!/usr/bin/env bash
# extC 全套自检 —— 编排层已搬到 Python：tools/check.py（检查项是数据，可选项 / 计时 / 分档）
#   用法： ./check.sh            （默认 = precommit：提交前档，≈2–3min）
#          ./check.sh all        （全量验收，含基准与 ASan/UBSan 语料 —— 显式才跑，十几分钟起）
#          ./check.sh smoke      （快速高信号集，≈20s —— 改完代码第一件事跑这个）
#          ./check.sh precommit  （提交前档：nightly 去掉分钟级深水项，≈2–3min）
#          ./check.sh nobench    （push 前档：非基准，去掉整轮断言版/ledger/lvl，≈3min）
#          ./check.sh nightly    （非基准全量：补回上面三项深水项，≈4min —— 每天/每周跑）
#          ./check.sh ratchet    （棘轮：生成物哈希 / 发射身份 / idle 指纹；只在改 codegen 后跑）
#          ./check.sh ci         （CI 档：精简正确性子集 —— 不判性能与指令数）
#          ./check.sh docs       （只跑文档/工具项，秒级）
#          ./check.sh --list     （看项名 / 组 / 最近耗时）
# `quick` 是 `nobench` 的历史别名（它**不是**"快"的意思，保留只为兼容 README/脚本）；跑它
# 会自己提示一句。
set -u
cd "$(dirname "$0")"
exec python3 tools/check.py "$@"
