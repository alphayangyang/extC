#!/usr/bin/env bash
# `@value`：拥有存储的值类型，从 place 拷贝要调用 `clone`；临时量仍是移动（../extc-docs/design/TYPE-MODEL.md §七）。
set -u
here=$(cd "$(dirname "$0")" && pwd)
EXTC="${EXTC:-$(cd "$here/../.." && pwd)/build/extc}"
src() { printf '%s/%s' "$here" "$1"; }
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
pass=0; fail=0
ok()  { pass=$((pass+1)); printf '  ok   %-24s %s\n' "$1" "$2"; }
bad() { fail=$((fail+1)); printf '  FAIL %-24s %s\n' "$1" "$2"; }

one() { # name file want-c-output
  local name="$1" s="$2" want="$3"
  if ! "$EXTC" -w --no-line-map -o "$tmp/$name.c" "$s" 2>"$tmp/e1"; then
    bad "$name" "extC: $(head -1 "$tmp/e1")"; return; fi
  if ! gcc -O2 -std=c11 -fwrapv -Wall -Wextra -Werror -o "$tmp/$name" "$tmp/$name.c" 2>"$tmp/e2"; then
    bad "$name" "gcc: $(head -1 "$tmp/e2")"; return; fi
  local got; got=$("$tmp/$name" | tr '\n' '|' | sed 's/|$//')
  [ "$got" = "$want" ] && ok "$name" "→ $got" || bad "$name" "期望 [$want] 实得 [$got]"
}
neg() { # name file want-substring
  local name="$1" s="$2" want="$3"
  if "$EXTC" -w --no-line-map -o "$tmp/n.c" "$s" 2>"$tmp/e"; then
    bad "$name" "被接受了（应被拒）"; return; fi
  if grep -qF -- "$want" "$tmp/e"; then ok "$name" "被拒 ✓"
  else bad "$name" "理由不对：$(grep -m1 error "$tmp/e" | cut -c1-64)"; fi
}

one clone_place "$(src clone_place.extc)" "a=1/1 c=2/99"
one move_temp   "$(src move_temp.extc)"   "t=2/5"
one assign_reads_target "$(src assign_reads_target.extc)" \
  "g=true glen=10 c=true r=true rlen=5"
one copy_points "$(src copy_points.extc)" \
  "live0=0|move=0|arg=1/1|assoc=1/2|method=17/3|field=4|ret=5|assign=6|indep=1/2|live1=64|live2=0"
one literal_field_move "$(src literal_field_move.extc)" "len=2 live=16|after=0"
one generic_arg_clone "$(src generic_arg_clone.extc)" \
  "forward=7|kept=5|hit-short=10|hit-long=20|len=2|live=16"
one contained_move "$(src contained_move.extc)" "10"
one contained_move_vector "$(src contained_move_vector.extc)" "259"
one contained_value_move "$(src contained_value_move.extc)" "52|0"
one match_alias_read "$(src match_alias_read.extc)" "2|16"
neg no_clone    "$(src errors/no_clone.extc)"     '`@value` needs a `clone` method'
neg with_nocopy "$(src errors/with_nocopy.extc)"  '`@value` and `@noCopy` cannot both'
neg moved_into_literal "$(src errors/moved_into_literal.extc)" 'was moved into'
neg no_copy_contained_field "$(src errors/no_copy_contained_field.extc)" 'is `@noCopy`: it may not be copied'
neg no_copy_contained_arg_twice "$(src errors/no_copy_contained_arg_twice.extc)" 'was moved into'
neg no_copy_aggregate_field "$(src errors/no_copy_aggregate_field.extc)" 'may not be copied by value: it holds'
neg value_aggregate_elem "$(src errors/value_aggregate_elem.extc)" 'whose copies are built by'
neg no_copy_match_alias "$(src errors/no_copy_match_alias.extc)" 'is a read-only `match` alias'
neg no_copy_match_alias_arg "$(src errors/no_copy_match_alias_arg.extc)" 'is a read-only `match` alias'
neg no_copy_instance_field "$(src errors/no_copy_instance_field.extc)" 'may not be copied by value: it holds'

printf '通过 %d，失败 %d\n' "$pass" "$fail"
[ "$fail" -eq 0 ]
