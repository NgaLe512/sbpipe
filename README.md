# sbpipe: cách build và chạy (QEMU x86-64, Linux 5.15.163)

## 1. Bật kernel debug rồi build lại kernel (máy build, làm một lần)
    cp debug.config ~/
    cd ~/linux-5.15.163
    ./scripts/kconfig/merge_config.sh -m .config ~/debug.config
    make olddefconfig
    grep -E 'PROVE_LOCKING=|DEBUG_ATOMIC_SLEEP=|CONFIG_KASAN=' .config   # phải ra 3 dòng =y
    export LOCALVERSION=-edu
    make -j"$(nproc)"

## 2. Build module và bộ test (máy build)
    cd ~/sbpipe
    make KDIR=~/linux-5.15.163 2>&1 | tee build.log
    modinfo -F vermagic sbpipe.ko          # phải bắt đầu bằng 5.15.163-edu
    grep -i warning build.log              # không được có dòng nào
    tar czf sbpipe.tgz *.ko tests/sbtest run_tests.sh

## 3. Khởi động QEMU (4 CPU, 2 GB RAM vì KASAN tốn bộ nhớ)
    qemu-system-x86_64 -m 2048 -smp 4 \
      -kernel ~/linux-5.15.163/arch/x86/boot/bzImage \
      -drive file=$HOME/rootfs.img,format=raw,if=virtio \
      -append "root=/dev/vda rw console=ttyS0" \
      -device virtio-net,netdev=n1 -netdev user,id=n1,hostfwd=tcp::2222-:22 \
      -nographic

## 4. Chép vào guest (terminal thứ hai trên máy build)
    scp -P 2222 sbpipe.tgz student@localhost:~/
Nếu QEMU chạy trên Windows còn build trong WSL, chạy scp từ PowerShell:
    scp -P 2222 \\wsl$\Ubuntu\home\<USER>\sbpipe\sbpipe.tgz student@localhost:

## 5. Chạy test (trong guest)
    mkdir -p sbpipe && tar xzf sbpipe.tgz -C sbpipe && cd sbpipe
    sudo ./run_tests.sh ; echo "exit=$?"
Driver đúng: TC01..TC19 đều PASS, exit=0 (mất khoảng 2 phút).

## 6. Chứng minh bộ test bắt được lỗi (lấy bằng chứng cho báo cáo)
    sudo ./run_tests.sh sbpipe_bug_sleep.ko    # ngủ khi giữ lock: nhiều test treo, FAIL
    sudo ./run_tests.sh sbpipe_bug_nolock.ko   # read() bỏ lock: dự kiến stress TC15/TC16 FAIL
Nếu máy bị treo sau bản lỗi, khởi động lại QEMU rồi mới chạy tiếp.

## 7. Lấy log về (máy build)
    scp -r -P 2222 student@localhost:~/sbpipe/results .
Mỗi thư mục results/<module>/ có: platform.log, test.log, dmesg.log, table.tex.

