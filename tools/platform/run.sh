#!/usr/bin/env bash
# 平台矩阵：在容器里从零构建 extC，再跑一档验收。
#
#   用法： tools/platform/run.sh [选项] [目标...]
#         tools/platform/run.sh                       # 默认 ubuntu-24.04 与 musl-24.04，tests 档
#         tools/platform/run.sh --all                 # 全部目标
#         tools/platform/run.sh arm64-ubuntu-24.04    # 只跑 aarch64（需要 qemu binfmt）
#   选项： --tier build|tests|ci|smoke   验收档（默认 tests；smoke 的数字绑作者机，见 README）
#          --jobs N                    容器内 make -jN（默认 min(nproc, 8)）
#          --list                      列出目标
#   目标： ubuntu-22.04 ubuntu-24.04 ubuntu-24.04-clang musl-24.04 arm64-ubuntu-24.04
#
# 判的是"这个平台能不能构建并通过验收"，不是快不快：不跑基准，也不看指令数。
# 需要 docker；aarch64 目标另需 qemu binfmt（README 给安装命令）。这项要拉镜像、装工具链，
# 因此是手动档，不进 check.sh 的日常档。
set -uo pipefail

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
cd "$root" || exit 1

ALL=(ubuntu-22.04 ubuntu-24.04 ubuntu-24.04-clang musl-24.04 arm64-ubuntu-24.04)
tier=tests
want=()
jobs=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)
[ "$jobs" -gt 8 ] && jobs=8

usage() { sed -n '2,16p' "$0"; }

while [ $# -gt 0 ]; do
  case "$1" in
    --tier) tier=${2:-}; shift 2 ;;
    --tier=*) tier=${1#--tier=}; shift ;;
    --jobs) jobs=${2:-}; shift 2 ;;
    --jobs=*) jobs=${1#--jobs=}; shift ;;
    --all) want=("${ALL[@]}"); shift ;;
    --list) printf '%s\n' "${ALL[@]}"; exit 0 ;;
    -h|--help) usage; exit 0 ;;
    -*) echo "未知选项：$1" >&2; exit 2 ;;
    *) want+=("$1"); shift ;;
  esac
done
case "$tier" in build|tests|ci|smoke) ;; *) echo "未知档：$tier" >&2; exit 2 ;; esac
case "$jobs" in ''|*[!0-9]*) echo "--jobs 要正整数：$jobs" >&2; exit 2 ;; esac
[ ${#want[@]} -eq 0 ] && want=(ubuntu-24.04 musl-24.04)

base_of() { case "$1" in
  ubuntu-22.04) echo ubuntu:22.04 ;;
  ubuntu-24.04|ubuntu-24.04-clang|musl-24.04) echo ubuntu:24.04 ;;
  arm64-ubuntu-24.04) echo ubuntu:24.04 ;;
  *) return 1 ;;
esac }
plat_of() { case "$1" in arm64-*) echo linux/arm64 ;; *) echo linux/amd64 ;; esac }
cc_of() { case "$1" in *-clang) echo clang ;; musl-*) echo musl-gcc ;; *) echo gcc ;; esac }
extra_of() { case "$1" in *-clang) echo clang ;; musl-*) echo musl-tools ;; *) echo "" ;; esac }

command -v docker >/dev/null || { echo "需要 docker" >&2; exit 2; }
docker info >/dev/null 2>&1 || { echo "docker 守护进程不可用" >&2; exit 2; }
for t in "${want[@]}"; do
  base_of "$t" >/dev/null 2>&1 || { echo "未知目标：$t（--list 看可选值）" >&2; exit 2; }
done

docs=$(cd "$root/.." && pwd)/extc-docs
logs=${TMPDIR:-/tmp}/extc-platform
mkdir -p "$logs"   # not wiped: two targets can run at once, and old logs are the only record of a red run

image_of() { echo "extc-platform:$1"; }

build_image() {
  local t=$1 base extra plat
  base=$(base_of "$t"); extra=$(extra_of "$t"); plat=$(plat_of "$t")
  local -a a=(--platform "$plat" -f "$here/Dockerfile.apt" --build-arg "BASE=$base" -t "$(image_of "$t")" "$here")
  [ -n "$extra" ] && a=(--build-arg "EXTRA_PKGS=$extra" "${a[@]}")
  timeout 1800 docker build "${a[@]}" >"$logs/image-$t.log" 2>&1 || {
    echo "镜像构建失败或超时（30 分钟上限，$t），日志：$logs/image-$t.log" >&2
    tail -20 "$logs/image-$t.log" >&2
    return 1
  }
}

printf '%-24s %-13s %-18s %-5s %s\n' target platform image result time

fail=0
for t in "${want[@]}"; do
  plat=$(plat_of "$t"); base=$(base_of "$t")
  if [ "$plat" = linux/arm64 ] && ! docker run --rm --platform linux/arm64 "$base" true >/dev/null 2>&1; then
    printf '%-24s %-13s %-18s %-5s %s\n' "$t" "$plat" "$base" skip \
      "需要 qemu binfmt：docker run --privileged --rm tonistiigi/binfmt --install arm64"
    fail=1
    continue
  fi
  if ! build_image "$t"; then
    printf '%-24s %-13s %-18s %-5s %s\n' "$t" "$plat" "$base" FAIL "镜像构建"
    fail=1
    continue
  fi
  log=$logs/run-$t.log
  rm -f "$log"
  start=$(date +%s)
  args=(--rm --platform "$plat"
        -e TIER="$tier" -e CC="$(cc_of "$t")" -e JOBS="$jobs"
        -v "$root":/src:ro -v "$here/in-container.sh":/in-container.sh:ro)
  [ -d "$docs" ] && args+=(-v "$docs":/extc-docs:ro -e EXTC_DOCS=/extc-docs)
  timeout 3600 docker run "${args[@]}" "$(image_of "$t")" sh /in-container.sh >"$log" 2>&1; rc=$?
  if [ "$rc" = 0 ]; then
    st=ok
  else
    st=FAIL
    fail=1
    [ "$rc" = 124 ] && echo "  $t 超过 60 分钟上限，已中止（日志：$log）" >&2
  fi
  cost=$(( $(date +%s) - start ))
  printf '%-24s %-13s %-18s %-5s %dm%02ds\n' "$t" "$plat" "$base" "$st" $((cost / 60)) $((cost % 60))
  if [ "$st" = FAIL ]; then
    echo "  失败输出尾部（$log）："
    tail -25 "$log" | sed 's/^/  | /'
  fi
done

echo "日志目录：$logs"
exit "$fail"
