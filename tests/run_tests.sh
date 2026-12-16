#!/bin/bash
M="mount"; P=0; F=0
t(){ local n="$1" e="$2"; shift 2
  if eval "$@" 2>/dev/null; then
    [ "$e" = "ok" ] && { echo "PASS: $n"; P=$((P+1)); } || { echo "FAIL: $n"; F=$((F+1)); }
  else
    [ "$e" = "fail" ] && { echo "PASS: $n"; P=$((P+1)); } || { echo "FAIL: $n"; F=$((F+1)); }
  fi; }
echo "=== Автотесты FUSE-ФС ==="
t "1. mkdir" ok "mkdir -p $M/d1"
t "2. create+write" ok "printf 'hi' > $M/d1/f.txt"
t "3. read" ok "cat $M/d1/f.txt | grep -q hi"
t "4. stat" ok "stat $M/d1/f.txt"
t "5. append" ok "printf '!' >> $M/d1/f.txt && cat $M/d1/f.txt | grep -q 'hi!'"
t "6. rmdir_nonempty_ENOTEMPTY" fail "rmdir $M/d1"
t "7. nested_mkdir" ok "mkdir -p $M/d1/sub"
t "8. nested_file" ok "printf 'x' > $M/d1/sub/g.txt"
t "9. read_nested" ok "cat $M/d1/sub/g.txt | grep -q x"
t "10. truncate_zero" ok "truncate -s 0 $M/d1/f.txt && stat $M/d1/f.txt | grep -q 'Size: 0'"
t "11. unlink" ok "rm $M/d1/f.txt"
t "12. cleanup" ok "rm $M/d1/sub/g.txt && rmdir $M/d1/sub && rmdir $M/d1"
echo ""
echo "=== ИТОГО: PASS=$P FAIL=$F ==="
