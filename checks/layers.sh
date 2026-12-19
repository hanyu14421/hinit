#!/bin/sh
# C6b 依赖方向锁：低层不许 include 更高层的头。
# 用法: ./layers.sh <src-root>   （层号取 src-root/layers.conf，或按目录序自动）
set -u
S=${1:-src}
CONF=$S/layers.conf
lv() {
  v=$( [ -f "$CONF" ] && awk -v k="$1" '$1==k{print $2}' "$CONF" || awk -v k="$1" 'BEGIN{n=0}$1==k{print n;f=1}END{if(!f)print 99}' )
  [ -z "$v" ] && v=99
  printf '%s' "$v"
}
BAD=0
# 层号取文件名 basename，不取目录名 —— 否则 src/core/prim.c 的 own 会是 "core"，
# lv=99 就把整个文件跳过，"0 处反向依赖"变成什么都没检查。
for f in $(find "$S" -name '*.c' -o -name '*.h' | grep -v "$CONF"); do
  rel=${f#$S/}
  b=$(basename "$f"); own=${b%.c}; own=${own%.h}
  mine=$(lv "$own"); [ "$mine" = 99 ] && continue
  grep -oE '#include "[^"]+"' "$f" 2>/dev/null | sed 's/#include "//; s/"$//; s#.*/##; s/\.h$//' | sort -u | while read -r d; do
    [ "$d" = "$own" ] && continue
    theirs=$(lv "$d"); [ "$theirs" = 99 ] && continue
    if [ "$theirs" -gt "$mine" ]; then
      printf '  FAIL  %-34s (L%s) → %-14s (L%s)\n' "$rel" "$mine" "$d" "$theirs"
    fi
  done
done | sort -u
CNT=$(for f in $(find "$S" -name '*.c' -o -name '*.h'); do b=$(basename "$f"); own=${b%.c}; own=${own%.h}; mine=$(lv "$own"); [ "$mine" = 99 ] && continue; grep -oE '#include "[^"]+"' "$f" 2>/dev/null | sed 's/#include "//; s/"$//; s#.*/##; s/\.h$//' | sort -u | while read -r d; do [ "$d" = "$own" ] && continue; t=$(lv "$d"); [ "$t" = 99 ] && continue; [ "$t" -gt "$mine" ] && echo x; done; done | wc -l)
echo "  === $CNT 处反向依赖 ==="
[ "$CNT" -eq 0 ]
