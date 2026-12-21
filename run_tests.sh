#!/bin/sh
# Chạy trong guest bằng root:  ./run_tests.sh [sbpipe.ko]
# Mã thoát 0 khi tất cả test đạt. Log nằm trong results/<tên module>/
cd "$(dirname "$0")" || exit 2
KO=${1:-sbpipe.ko}
MOD=$(basename "$KO" .ko)
OUT=results/$MOD
[ "$(id -u)" = 0 ] || { echo "Cần chạy bằng sudo"; exit 2; }
mkdir -p "$OUT"
rm -f "$OUT"/*
for m in sbpipe sbpipe_bug_sleep sbpipe_bug_nolock; do
	rmmod $m 2>/dev/null
done
dmesg -C

result() { # mã kết_quả tên
	echo "$1 $2 $3" | tee -a "$OUT/test.log"
}

{
	echo "uname -r: $(uname -r)"
	echo "arch: $(uname -m)   CPU: $(nproc)"
	echo "module: $KO"
	date
} | tee "$OUT/platform.log"
[ "$(nproc)" -ge 2 ] || { echo "Cần ít nhất 2 CPU"; exit 2; }

insmod "./$KO" || { echo "insmod thất bại"; dmesg; exit 1; }
udevadm settle 2>/dev/null
sleep 1
./tests/sbtest "$(cat /sys/module/$MOD/parameters/capacity)" 2>&1 |
	tee -a "$OUT/test.log"

# TC17: rmmod bị từ chối khi còn file mở; đóng hết thì gỡ sạch
ok=PASS
exec 3<>/dev/sbpipe0
rmmod "$MOD" 2>>"$OUT/test.log" && ok=FAIL
exec 3>&-
rmmod "$MOD" || ok=FAIL
udevadm settle 2>/dev/null
[ -e /dev/sbpipe0 ] || [ -e /dev/sbpipe1 ] && ok=FAIL
[ -e /sys/class/sbpipe ] && ok=FAIL
grep -qw sbpipe /proc/devices && ok=FAIL
result TC17 $ok rmmod_va_don_dep

# TC18: tham số capacity (100 byte hợp lệ, 10 byte bị từ chối)
ok=PASS
if insmod "./$KO" capacity=100; then
	udevadm settle 2>/dev/null
	sleep 1
	n=$(head -c 500 /dev/zero | dd of=/dev/sbpipe0 bs=500 count=1 \
		oflag=nonblock 2>&1 | grep -o '^[0-9]* bytes' )
	[ "$n" = "100 bytes" ] || ok=FAIL
	rmmod "$MOD" || ok=FAIL
else
	ok=FAIL
fi
insmod "./$KO" capacity=10 2>/dev/null && { ok=FAIL; rmmod "$MOD"; }
result TC18 $ok tham_so_capacity

# TC19: dmesg không có oops/BUG/WARNING
dmesg > "$OUT/dmesg.log"
ok=PASS
grep -E 'Oops|BUG:|WARNING:|possible (circular|recursive)|KASAN|general protection|blocked for more than' \
	"$OUT/dmesg.log" && ok=FAIL
result TC19 $ok dmesg_sach

# bảng kết quả cho báo cáo LaTeX
awk '$2=="PASS"||$2=="FAIL" { n=$3; gsub(/_/,"\\_",n);
	printf "%s & \\texttt{%s} & %s \\\\\n", $1, n, $2 }' \
	"$OUT/test.log" > "$OUT/table.tex"

total=$(grep -cE '^TC[0-9]+ (PASS|FAIL)' "$OUT/test.log")
fail=$(grep -cE '^TC[0-9]+ FAIL' "$OUT/test.log")
echo "Tổng: $total, không đạt: $fail" | tee -a "$OUT/test.log"
[ "$total" = 19 ] && [ "$fail" = 0 ]
