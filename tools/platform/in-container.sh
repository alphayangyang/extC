#!/bin/sh
# 平台矩阵的容器内那一半：复制源码树 -> 从零构建 -> 跑一档验收。
# 由 tools/platform/run.sh 用 docker run 调用；读环境变量 TIER / CC / JOBS / EXTC_DOCS。
set -eu

TIER=${TIER:-tests}
CC=${CC:-cc}
JOBS=${JOBS:-2}
export CC

work=/work
rm -rf "$work"
mkdir -p "$work"
# /src 以只读挂进来。宿主那份 build/ 必须排除：带进容器会让 make 以为目标是最新的，跳过编译。
(cd /src && tar -cf - --exclude=./build .) | (cd "$work" && tar -xf -)
cd "$work"

# 复制品保留宿主的 uid，而容器里通常以 root 跑；git 会以「dubious ownership」拒绝这份工作树，
# 于是 check_tree.py 与 check_doc_facts.py（两者都用 git 列文件）报出来的红是 uid 判据，不是
# 平台判据。只放行这个一次性容器里的所有目录，宿主配置不动。
# 只读挂载的 /src 与 /extc-docs 也是宿主属主，同样需要。
git config --global --add safe.directory '*' 2>/dev/null || true

echo "== 目标：$(uname -m) / $(cc --version | head -1)"
echo "== libc：$(ldd --version 2>&1 | head -1)"

if ! make -j"$JOBS" >/tmp/build.log 2>&1; then
  echo "== 构建失败"
  grep -E 'error:|Error' /tmp/build.log | head -20
  exit 1
fi

warnings=$(grep -c 'warning:' /tmp/build.log || true)
echo "== 编译警告：$warnings"
if [ "$warnings" -ne 0 ]; then
  grep 'warning:' /tmp/build.log | head -10
  exit 2
fi

case "$TIER" in
  build) echo "== 构建档通过" ;;
  tests) ./tests/run.sh ;;
  ci)    ./check.sh ci ;;
  smoke) ./check.sh smoke ;;
  *) echo "未知档：$TIER" >&2; exit 64 ;;
esac
