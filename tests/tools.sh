#!/bin/bash
# Exercises the everyday commands, one line each: ok or FAIL. The last two
# need a network. On ConjureOS: bash /usr/share/conjure/tests/tools.sh
cd "${TT_DIR:-/tmp}" && rm -rf tt && mkdir tt && cd tt || exit 1
HERE=$(pwd -P)
t() { local name=$1; shift; if out=$("$@" 2>&1); then echo "ok   $name"; else echo "FAIL $name: $(echo "$out" | head -3)"; fi; }
eq() { local name=$1 want=$2; shift 2; got=$("$@" 2>&1); if [ "$got" = "$want" ]; then echo "ok   $name"; else echo "FAIL $name: wanted [$want] got [$(echo "$got" | head -3)]"; fi; }
printf 'b 2\na 1\nc 3\na 1\n' > f.txt
eq which-ls /usr/bin/ls which ls
eq ls "f.txt" ls
t  ls-l ls -la --color=always /
eq cat-wc "4" sh -c 'cat f.txt | wc -l'
eq sort-uniq "3" sh -c 'sort f.txt | uniq | wc -l'
eq cut-tr "B" sh -c 'head -1 f.txt | cut -d" " -f1 | tr a-z A-Z'
eq sed "x 2" sh -c 'sed -n "1s/b/x/p" f.txt'
eq sed-E "b-2" sh -c 'sed -E -n "1s/(.) (.)/\1-\2/p" f.txt'
eq awk "6" awk '{s+=$2} END {print s-1}' f.txt
eq grep-c "2" grep -c '^a' f.txt
eq grep-P "b 2" grep -P '^b\s\d$' f.txt
eq grep-r "./f.txt:c 3" grep -r 'c 3' .
t  egrep sh -c 'egrep "a|b" f.txt'
eq find "./f.txt" find . -name '*.txt' -type f
eq find-exec "4 ./f.txt" find . -name f.txt -exec wc -l {} \;
eq xargs "f.txt" sh -c 'echo f.txt | xargs ls'
eq cp-mv-ln "b 2" sh -c 'cp f.txt g.txt && mv g.txt h.txt && ln -s h.txt l && head -1 l'
eq readlink "h.txt" readlink l
eq realpath "$HERE/h.txt" realpath l
eq stat "16" stat -c %s f.txt
eq du "yes" sh -c 'du -sh . >/dev/null && echo yes'
t  df df -h /
eq diff "< b 2" bash -c 'diff f.txt <(sed 1s/b/z/ f.txt) | grep "^<"'
eq cmp "same" sh -c 'cmp -s f.txt h.txt && echo same'
eq patch "z 2" sh -c 'sed 1s/b/z/ f.txt > n.txt; diff -u f.txt n.txt > p.diff; cp f.txt o.txt; patch -s o.txt p.diff && head -1 o.txt'
eq tar-gzip "b 2" sh -c 'tar czf a.tgz f.txt && mkdir x && tar xzf a.tgz -C x && head -1 x/f.txt'
eq gzip "4" sh -c 'gzip -k f.txt && zcat f.txt.gz | wc -l'
eq xz-bzip2 "4" sh -c 'xz -k f.txt && bzip2 -k f.txt && xz -dc f.txt.xz | wc -l'
eq zip "f.txt" sh -c 'zip -q z.zip f.txt && unzip -Z1 z.zip'
eq md5 "$(printf 'b 2\na 1\nc 3\na 1\n' | md5sum)" sh -c 'md5sum < f.txt'
eq sha256 "64" sh -c 'sha256sum f.txt | cut -d" " -f1 | tr -d "\n" | wc -c'
eq base64 "aGk=" sh -c 'printf hi | base64'
eq seq-paste "1+2+3" sh -c 'seq 3 | paste -sd+'
eq date "1" sh -c 'date +%Y | grep -c 20'
eq mktemp "1" sh -c 'f=$(mktemp) && test -f $f && echo 1'
eq env "v" env X=v printenv X
eq timeout "124" sh -c 'timeout 1 sleep 5; echo $?'
t  id id -u
eq uname "Linux" uname -s
t  nproc nproc
eq tty-stty "ok" sh -c 'tty >/dev/null && stty size >/dev/null && echo ok'
eq jq "2" sh -c 'echo "{\"a\":[1,2]}" | jq ".a[1]"'
eq tree "1" sh -c 'tree x | grep -c f.txt'
eq file "ASCII text" sh -c 'file -b f.txt'
eq make "made" sh -c 'printf "all:\n\t@echo made\n" > Makefile && make -s'
eq tput "ok" sh -c 'tput cols >/dev/null && echo ok'
eq dd "1024" sh -c 'dd if=/dev/zero of=z bs=1024 count=1 2>/dev/null && stat -c %s z'
eq head-c "3" sh -c 'head -c 3 /dev/urandom | wc -c'
eq tee "hi" sh -c 'echo hi | tee t.out >/dev/null && cat t.out'
eq curl "200" sh -c 'curl -sS -m 20 -o /dev/null -w "%{http_code}" https://example.org'
eq wget "1" sh -c 'wget -q -T 20 -O - http://example.org | grep -c "Example Domain" | head -1'
eq free "1" sh -c 'free -m | grep -c Mem'
eq uptime "1" sh -c 'uptime | grep -c up'
eq ps-self "1" sh -c 'ps -o pid= -p $$ | wc -l'
eq ps-comm "sleep" sh -c 'sleep 3 & ps -o comm= -p $!'
t ps-ef sh -c 'ps -ef | grep "[b]ash"'
eq pgrep "1" sh -c 'sleep 3 & pgrep -x sleep | grep -c $!'
eq pkill "gone" sh -c 'sleep 30 & p=$!; pkill -x sleep; wait $p 2>/dev/null; kill -0 $p 2>/dev/null || echo gone'
t  top sh -c 'top -b -n 1 | head -12 | grep -q PID'
echo "TOOLS done"
