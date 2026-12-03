#!/usr/bin/env bash
# 注解的常设验收：`@inline` / `@unchecked` 要**真的生效**，错的注解要**编译期报错**。
#
# 判据分两类：
#   · 正例 —— 必须编过，而且生成的 C 里要**真的**有那个效果（"接受了但什么也没做"是最坏的一种）
#       - `@inline`  -> 生成的 C 里出现 EXTC_INLINE
#       - `@unchecked` -> 那个函数体里的边界检查**消失**，同一文件里未标注的函数体里**仍在**
#   · 反例 —— 必须被编译期挡掉，而且消息里要能认出问题（不是"生成的文件第几行"）
set -u
cd "$(dirname "$0")/../.."
EXTC=./build/extc
pass=0; fail=0
ok()  { printf '  \033[32mok\033[0m   %s\n' "$1"; pass=$((pass+1)); }
bad() { printf '  \033[31mFAIL\033[0m %s\n' "$1"; fail=$((fail+1)); }

echo "== 正例：@inline 必须真的落到生成的 C 上 =="
for f in tests/annot/*.extc; do
    case "$(basename "$f")" in no_*|unchecked_*) continue ;; esac
    n=$(basename "$f" .extc)
    if ! out=$($EXTC "$f" 2>&1); then bad "$n （应该编过）"; echo "$out" | head -3 | sed 's/^/        /'; continue; fi
    if echo "$out" | grep -q "EXTC_INLINE"; then ok "$n  ->  EXTC_INLINE 出现在生成的 C 里"
    else bad "$n （编过了，但生成代码里没有内联属性 ⇒ 静默失效）"; fi
done

echo "== 正例：@unchecked 必须真的去掉边界检查，而且**只**去掉自己那个函数体的 =="
# 孪生文件由 sed 现生成（把那一行注解删掉）—— "两份只差这一行"是这条判据的前提，
# 手抄一份迟早会漂，而漂了之后"输出相同"就变成了在比两份不同的程序。
TMPA=$(mktemp -d) || exit 1
trap 'rm -rf "$TMPA"' EXIT INT TERM
sed 's/^@unchecked$//' tests/annot/unchecked_mixed.extc > "$TMPA/plain_mixed.extc"
sed 's/^@unchecked$//' tests/annot/unchecked_all.extc   > "$TMPA/plain_all.extc"

if "$EXTC" -w --no-line-map -o "$TMPA/mixed.c" tests/annot/unchecked_mixed.extc \
   && "$EXTC" -w --run tests/annot/unchecked_mixed.extc > "$TMPA/with.out" 2>&1 \
   && "$EXTC" -w --run "$TMPA/plain_mixed.extc"        > "$TMPA/plain.out" 2>&1; then
    if cmp -s "$TMPA/with.out" "$TMPA/plain.out"; then
        ok "@unchecked 与不加注解输出逐字节相同  ->  $(cat "$TMPA/with.out")"
    else
        bad "@unchecked 改变了输出（这一条必须是 0 字节差异）"
        diff "$TMPA/with.out" "$TMPA/plain.out" | head -4 | sed 's/^/        /'
    fi
else
    bad "@unchecked 正例：编译或运行失败"
fi

if "$EXTC" -w --no-line-map -o "$TMPA/all.c" tests/annot/unchecked_all.extc \
   && "$EXTC" -w --no-line-map -o "$TMPA/all_plain.c" "$TMPA/plain_all.extc" \
   && "$EXTC" -w --run tests/annot/unchecked_all.extc >/dev/null 2>&1; then
    # 逐函数断言：从生成的 C 里按名字取出函数体，只看那一段。
    # 整文件计数会被库代码（`std::io` 自己的函数体里全是下标）污染，所以逐函数取。
    if python3 - "$TMPA/mixed.c" "$TMPA/all.c" "$TMPA/all_plain.c" <<'PY'
import re, sys

def body(src, name):
    """The C body of \`name\`, from its definition line to the first line that is only \`}\`."""
    lines = src.splitlines()
    pat = re.compile(r'^static\s+[\w ]*\**\s*%s\s*\(' % re.escape(name))
    for k, ln in enumerate(lines):
        if pat.match(ln) and ln.rstrip().endswith('{'):
            out = []
            for j in range(k + 1, len(lines)):
                if lines[j] == '}':
                    return '\n'.join(out)
                out.append(lines[j])
    return None

def has_check(text):
    return ('extc_checkedIndex' in text) or ('_index(' in text)

mixed = open(sys.argv[1], encoding='utf-8').read()
allc  = open(sys.argv[2], encoding='utf-8').read()
plain = open(sys.argv[3], encoding='utf-8').read()

bad = 0
# ① 同一个文件里：标注过的没有检查，未标注的仍然有（自由函数与方法各一对）
for name, want in (('sumChecked', True), ('sumFree', False),
                   ('tape_checkedTotal', True), ('tape_freeTotal', False)):
    b = body(mixed, name)
    if b is None:
        print('        找不到函数体 %s' % name); bad = 1; continue
    got = has_check(b)
    if got != want:
        print('        %s：检查%s（期望%s）' % (name, '还在' if got else '没了',
                                              '在' if want else '没了')); bad = 1

# ② 全部下标都在 @unchecked 里 ⇒ 整份生成物里一条检查都不剩；孪生文件相反（否则判据是空的）
n_all   = allc.count('extc_checkedIndex') + allc.count('slice_u8_index')
n_plain = plain.count('extc_checkedIndex') + plain.count('slice_u8_index')
if n_all != 0:
    print('        整文件里还剩 %d 处检查（期望 0）' % n_all); bad = 1
if n_plain == 0:
    print('        孪生文件里也没有检查 ⇒ 这条判据是空的'); bad = 1
sys.exit(bad)
PY
    then
        ok "生成物：@unchecked 的函数体里 \`extc_checkedIndex\`/\`_index(\` 为 0 处，未标注的仍在（自由函数 + 方法各一对）"
        ok "生成物：整份 C 里 0 处检查；孪生（只少那一行注解）里 2+2 处 ⇒ 不是"本来就没发""
    else
        bad "@unchecked 生成物判据：检查没有按函数粒度消失（见上）"
    fi
else
    bad "@unchecked 生成物判据：编译失败"
fi

echo "== G1/G2：\`!\` 签错了必须 trap 且 rc=1（带 file:line）=="
# 修复前：`?ref` 的 `!` 是裸解引用（rc=255、stderr 空）；`option`/`result` 的 `!` 直读载荷
# （rc=0 / rc=载荷，无 trap）✗。判据比 tests/traps 更严：不但要有 `trap:`，rc 还必须正好是 1。
for f in tests/traps/sign_nullref.extc tests/traps/sign_option_none.extc tests/traps/sign_result_failure.extc; do
    n=$(basename "$f" .extc)
    out=$(timeout 60 "$EXTC" -w --run "$f" 2>&1); rc=$?
    if [ "$rc" -eq 1 ] && printf '%s' "$out" | grep -qE "^$f:[0-9]+: trap: "; then
        ok "G1/G2 $n  ->  rc=1，$(printf '%s' "$out" | head -1 | cut -c1-72)"
    else
        bad "G1/G2 $n （rc=$rc；期望 rc=1 且 \"$f:行号: trap: ...\"）"
        printf '%s\n' "$out" | head -2 | sed 's/^/        /'
    fi
done

echo "== G3/G4：@unchecked 关掉**全部**检查；孪生（只少注解）四类都 trap 且 rc=1 =="
# G3 是生成物判据：标注过的产物里不许留下任何一类检查调用。
# G4 是孪生判据：把同一份文件里那一行 `@unchecked` 删掉，四类危险都必须 trap 且 rc=1
# —— 同时孪生产物里必须**有**那些检查，否则"标注版没有检查"可能只是"检查本来就没发"。
CHECK_RE='extc_trap|extc_narrow|extc_checkedIndex|extc_checkedRange|extc_divI|extc_modI|extc_divU|extc_modU|extc_shiftCount|extc_refAssert|extc_tagAssert|_index\('
for t in oob div0 nullref narrow; do
    f=tests/annot/unchecked_trap_$t.extc
    sed 's/^@unchecked$//' "$f" > "$TMPA/plain_trap_$t.extc"
    if ! "$EXTC" -w --no-line-map -o "$TMPA/ann_trap_$t.c" "$f" 2>"$TMPA/ann_trap_$t.err"; then
        bad "G3 $t：@unchecked 版编不过"; head -3 "$TMPA/ann_trap_$t.err" | sed 's/^/        /'; continue
    fi
    left=$(grep -oE "$CHECK_RE" "$TMPA/ann_trap_$t.c" | sort -u | tr '\n' ' ')
    if [ -n "$left" ]; then
        bad "G3 $t：@unchecked 产物里仍有检查：$left"
    else
        ok "G3 $t：@unchecked 产物零检查调用"
    fi
    if ! "$EXTC" -w --no-line-map -o "$TMPA/plain_trap_$t.c" "$TMPA/plain_trap_$t.extc" 2>"$TMPA/plain_trap_$t.err"; then
        bad "G4 $t：孪生编不过"; head -3 "$TMPA/plain_trap_$t.err" | sed 's/^/        /'; continue
    fi
    if ! grep -qE "$CHECK_RE" "$TMPA/plain_trap_$t.c"; then
        bad "G4 $t：孪生产物里没有检查 ⇒ G3 那条判据是空的"
    fi
    out=$(timeout 60 "$EXTC" -w --run "$TMPA/plain_trap_$t.extc" 2>&1); rc=$?
    if [ "$rc" -eq 1 ] && printf '%s' "$out" | grep -qE ":[0-9]+: trap: "; then
        ok "G4 $t：孪生 trap 且 rc=1  ->  $(printf '%s' "$out" | head -1 | cut -c1-72)"
    else
        bad "G4 $t：孪生没有 trap 或 rc≠1（rc=$rc）"
        printf '%s\n' "$out" | head -2 | sed 's/^/        /'
    fi
done

echo "== G3（行为侧）：@unchecked 与孪生输出逐字节相同 —— 注解不许改变结果 =="
sed 's/^@unchecked$//' tests/annot/unchecked_checks.extc > "$TMPA/plain_checks.extc"
if "$EXTC" -w --run tests/annot/unchecked_checks.extc > "$TMPA/checks_with.out" 2>&1 \
   && "$EXTC" -w --run "$TMPA/plain_checks.extc" > "$TMPA/checks_plain.out" 2>&1; then
    if cmp -s "$TMPA/checks_with.out" "$TMPA/checks_plain.out" \
       && grep -q 'r=65' "$TMPA/checks_with.out"; then
        ok "unchecked_checks：七类检查都关掉，输出仍是 $(cat "$TMPA/checks_with.out")"
    else
        bad "unchecked_checks：注解改变了输出（期望逐字节相同且含 r=65）"
        diff "$TMPA/checks_with.out" "$TMPA/checks_plain.out" | head -4 | sed 's/^/        /'
    fi
else
    bad "unchecked_checks：编译或运行失败"
fi

echo "== 反例：错的注解必须编译期报错 =="
for f in tests/annot/no_*.extc; do
    n=$(basename "$f" .extc)
    want=$(grep -m1 '^// expect-error:' "$f" | sed 's|^// expect-error: *||')
    if out=$($EXTC "$f" -o /dev/null 2>&1); then bad "$n （应该报错但通过了）"; continue; fi
    if echo "$out" | grep -qF -- "$want"; then ok "$n  ->  $(echo "$out" | head -1 | sed 's/^[^ ]*: //' | cut -c1-58)"
    else bad "$n （报错了，但不是期望的那条：想要「$want」）"; echo "$out" | head -2 | sed 's/^/        /'; fi
done
echo "== F13：@inline 的调用图判定要线性、要精确 =="
# 判据四条：
#   ① 无环的深链必须编过（旧实现按"跳数 > 64"猜有环，80 层链被假拒）；
#   ② 分叉图必须**线性**判定（旧实现按路径展开，40 层宽 2 的格点是指数，实测 30 层 2.3 s / 34 层 35.6 s）；
#   ③ 判定要看"自己是否在环上"，不是"某个后代是否递归"：@inline 一个调用真递归函数的普通函数是合法的。
#   ④ 同上，隔一层：调用链本身不回到自己就必须接受，无论链尾那个函数递归得多深。
# 图由 python 现生成（层数就是判据的一部分，手抄的 80 层文件改层数时容易漏改一半）。
F13=$TMPA/f13
mkdir -p "$F13"
python3 - "$F13" <<'PY'
import sys

d = sys.argv[1]

def emit(name, text):
    with open('%s/%s.extc' % (d, name), 'w', encoding='utf-8') as f:
        f.write(text)

# ① 80 层单链，无环，@inline 在链头
n = 80
body = ['@inline fn q0(n: i64) -> i64 { return q1(n) + 1 }']
for i in range(1, n):
    body.append('fn q%d(n: i64) -> i64 { return q%d(n) + 1 }' % (i, i + 1))
body.append('fn q%d(n: i64) -> i64 { return n }' % n)
body.append('fn main() { println(q0(7)) }')
emit('deep_chain', '\n'.join(body) + '\n')

# ② 宽 2、40 层：每个函数调下一层的两个 ⇒ 旧实现走 2^40 条路径
lvl = 40
body = ['@inline fn a0(n: i64) -> i64 { return a1(n) + b1(n) }',
        'fn b0(n: i64) -> i64 { return a1(n) + b1(n) }']
for i in range(1, lvl):
    call = 'a%d(n) + b%d(n)' % (i + 1, i + 1)
    body.append('fn a%d(n: i64) -> i64 { return %s }' % (i, call))
    body.append('fn b%d(n: i64) -> i64 { return %s }' % (i, call))
body.append('fn a%d(n: i64) -> i64 { return n }' % lvl)
body.append('fn b%d(n: i64) -> i64 { return n }' % lvl)
body.append('fn main() { println(a0(1)) }')
emit('lattice', '\n'.join(body) + '\n')

# ③ 80 层真环：必须拒（旧实现也拒，但拒的理由是跳数，不是环）
body = ['@inline fn d0(n: i64) -> i64 { return d1(n) + 1 }']
for i in range(1, n):
    body.append('fn d%d(n: i64) -> i64 { return d%d(n) + 1 }' % (i, i + 1))
body.append('fn d%d(n: i64) -> i64 { return d0(n) + 1 }' % n)
body.append('fn main() { println(d0(3)) }')
emit('deep_cycle', '\n'.join(body) + '\n')

# ④ @inline 一个（隔一层）调用真递归函数的普通函数：它自己不在环上，必须编过。
#   隔一层是关键：判定问的是"调用链能否回到自己"，不是"可达集合里有没有递归后代"。
emit('callee_rec', '\n'.join([
    '@inline fn top(n: i64) -> i64 { return mid(n) + 1 }',
    'fn mid(n: i64) -> i64 { return rec(n) + 1 }',
    'fn rec(n: i64) -> i64 { if n <= 0 { return 0 } return rec(n - 1) + 2 }',
    'fn main() { println(top(3)) }',
]) + '\n')
PY

if out=$(timeout 60 "$EXTC" -w --run "$F13/deep_chain.extc" 2>&1) && [ "$out" = "87" ]; then
    ok "F13 ① 80 层无环链 + @inline 链头  ->  $out"
else
    bad "F13 ① 80 层无环链被拒或算错（旧实现按 64 跳猜环）: $(printf '%s' "$out" | head -1)"
fi

t0=$(date +%s%N)
if timeout 20 "$EXTC" -w --no-line-map -o "$F13/lattice.c" "$F13/lattice.extc" 2>"$F13/lattice.err"; then
    ms=$(( ($(date +%s%N) - t0) / 1000000 ))
    if [ "$ms" -lt 5000 ]; then ok "F13 ② 40 层分叉图线性判定  ->  ${ms} ms"
    else bad "F13 ② 40 层分叉图编过了但太慢（${ms} ms，判据是 <5000）"; fi
else
    bad "F13 ② 40 层分叉图编不过或超时（旧实现指数展开）: $(head -1 "$F13/lattice.err")"
fi

if out=$("$EXTC" "$F13/deep_cycle.extc" -o /dev/null 2>&1); then
    bad "F13 ③ 80 层真环应该被拒"
elif printf '%s' "$out" | grep -qF 'cannot be honoured'; then
    ok "F13 ③ 80 层真环仍然拒  ->  $(printf '%s' "$out" | head -1 | cut -c1-58)"
else
    bad "F13 ③ 80 层真环报错了，但不是期望的那条: $(printf '%s' "$out" | head -1)"
fi

if out=$(timeout 60 "$EXTC" -w --run "$F13/callee_rec.extc" 2>&1) && [ "$out" = "8" ] \
   && "$EXTC" -w --no-line-map -o "$F13/callee_rec.c" "$F13/callee_rec.extc" \
   && grep -q EXTC_INLINE "$F13/callee_rec.c"; then
    ok "F13 ④ @inline 隔一层调真递归函数：合法且真的内联  ->  $out"
else
    bad "F13 ④ @inline 调用真递归函数被误拒（后代递归不是拒绝理由）: $(printf '%s' "$out" | head -1)"
fi

echo "通过 $pass，失败 $fail"
[ $fail -eq 0 ]
