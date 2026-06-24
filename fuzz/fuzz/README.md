# pKVM IA Fuzz Automation


1. `work/test/vmm` 加载guest
2. `work/fuzz/host_run_case.sh` 在 host 内执行单个 case，先把 case 写入 `/sys/kernel/debug/pkvm_fuzz/control`，再运行固定 guest。
3. `work/fuzz/run.sh` 在宿主机通过 ssh 批量驱动 host 执行 corpus。
4. guest/vmm 卡死时，host 内 watchdog 会把 case 标成 `guest_timeout`。
5. host 整体卡死或 ssh 失联时，宿主机侧 watchdog 会自动重启 pKVM host 并继续跑后续样例。
6. 触发异常的 case、stdout、dmesg、host log、serial log 都会被归档。

## 目录

- `corpus/`: debugfs 控制样例
- `out/<run-id>/`: 每轮 fuzz 结果
- `host_run_case.sh`: host 内单 case 执行器
- `run.sh`: 宿主机侧批处理入口

## 快速使用

先在本机启动 pKVM host：

```sh
make -C work pkvm-run
```

host 起好并能 ssh 后，执行：

```sh
PKVM_FUZZ_SSH_USER=root \
PKVM_FUZZ_SSH_KEY=$HOME/.ssh/id_rsa \
PKVM_FUZZ_SHARE_DIR_REMOTE=/mnt/shared \
PKVM_FUZZ_GUEST_IMAGE_REMOTE=/mnt/share/test/guest \
sh work/fuzz/run.sh
```

如果你希望 runner 自己起 host：

```sh
PKVM_FUZZ_START_HOST=1 \
PKVM_FUZZ_SSH_USER=root \
PKVM_FUZZ_SSH_KEY=$HOME/.ssh/id_rsa \
PKVM_FUZZ_SHARE_DIR_REMOTE=/mnt/shared \
PKVM_FUZZ_GUEST_IMAGE_REMOTE=/mnt/share/test/guest \
sh work/fuzz/run.sh
```

结果在 `work/fuzz/out/<run-id>/`。

## AFL++ 接入

AFL++ 入口是 `make pkvm-afl-fuzz`。它会：

- 只把 `fuzz/corpus/*.case` 复制到 `fuzz/afl/in/`，避免把 guest `.bin` 当成 pKVM control 输入。
- 用 `afl-clang-fast` 或 `afl-gcc` 构建 `fuzz/afl/pkvm-afl-runner`。
- 让 AFL++ 通过 `@@` 生成单个文本 case。
- 通过 `fuzz/afl_run_one.sh` ssh 到 pKVM host，写 `/sys/kernel/debug/pkvm_fuzz/control` 并运行固定 VMM。
- 读取 `/sys/kernel/debug/pkvm/vmexit_trace`，由 runner hash 后写入 AFL coverage map，作为 hypervisor 侧反馈。

先启动 pKVM host 并确认 ssh 可用：

```sh
make pkvm-run
ssh -p 2222 root@127.0.0.1 true
```

然后启动 AFL++：

```sh
PKVM_FUZZ_SSH_USER=root \
PKVM_FUZZ_SHARE_DIR_REMOTE=/mnt/share \
PKVM_FUZZ_GUEST_IMAGE_REMOTE=/mnt/share/test/guest \
make pkvm-afl-fuzz
```

常用 AFL++ 参数可以通过 Makefile 变量覆盖：

```sh
PKVM_AFL_FUZZ=afl-fuzz \
PKVM_AFL_CC=afl-gcc \
PKVM_AFL_TIMEOUT=60000 \
PKVM_FUZZ_GUEST_TIMEOUT=20 \
PKVM_FUZZ_SSH_TIMEOUT=40 \
make pkvm-afl-fuzz
```

AFL++ 输出在 `fuzz/afl/out/`。每次目标执行的中间产物在 `fuzz/afl/work/<pid>/`，包括 `status`、`hyp_trace`、`stdout.log`、`dmesg.log`。如果要保留 host 侧 9p 中间目录，设置：

```sh
PKVM_AFL_KEEP_ARTIFACTS=1 make pkvm-afl-fuzz
```

注意：当前 AFL feedback 来自已有的 hyp `vmexit_trace`，粒度是 pKVM hypercall/vmexit，不是源码行覆盖率。如果后续实现 `dump_hyp_cov` 这类 hyp bitmap hypercall，可以把 `fuzz/afl_run_one.sh` 里的 `hyp_trace` 替换成真正 hyp coverage dump，`fuzz/afl_pkvm_runner.c` 的 hash feed 逻辑可以继续复用。

常用环境变量：

```sh
PKVM_FUZZ_GUEST_TIMEOUT=20
PKVM_FUZZ_SSH_TIMEOUT=40
PKVM_FUZZ_SHARE_DIR_REMOTE=/mnt/shared
PKVM_FUZZ_GUEST_IMAGE_REMOTE=/mnt/share/test/guest
PKVM_FUZZ_QEMU_SNAPSHOT=0
PKVM_FUZZ_MONITOR_SOCKET=/home/dell/paper/pkvm-ia/work/qemu-monitor-socket
PKVM_FUZZ_RESTART_ON_HANG=1
PKVM_FUZZ_KEEP_GOING=1
```

这里的关键点是：`guest` 应该尽量稳定、可重复运行，它的职责只是把执行流带进 `pkvm_high.c`。真正的 fuzz 输入通过 debugfs 控制 `fake_pkvm_*` 的 `func_id`、`seed`、`flags`、`repeat`、`case_id`，而不是破坏 guest 指令本身。

## debugfs case 格式

每个 case 都是普通文本，写入 `/sys/kernel/debug/pkvm_fuzz/control`：

```text
enabled=1
func_id=15
seed=0x1001
flags=0
repeat=1
case_id=1
```

字段说明：

- `enabled`: 是否启用当前 case。
- `func_id`: 要调用的 `fake_pkvm_*` 编号。
- `seed`: 本轮 mutate 的确定性 seed。
- `flags`: 额外行为开关，当前 `0x1` 表示运行前再按 seed 随机挑一次 `func_id`。
- `repeat`: 这个 case 生效的次数，通常设 `1`。
- `case_id`: 仅用于日志和归档对齐。

## 当前判定逻辑

- `ok`: `vmm` 正常退出，且新产生的 `dmesg` / `stdout` 里没有明显 crash 特征。
- `nonzero_exit`: `vmm` 返回非 0。
- `crash_signature`: 新增日志里匹配到 `BUG:`、`Oops:`、`panic`、`KASAN:` 等关键字。
- `guest_timeout`: guest/vmm 在 host 内超时，没有正常返回。
- `guest_hang`: ssh 调用超时，但本地 qemu monitor socket 仍然可响应，说明更像是 guest 或 host 内核卡死，而不是 qemu 进程直接消失。
- `host_timeout`: ssh 调用整体超时，通常意味着 host 或 qemu 已经卡死。
- `host_unreachable`: ssh 连接失败，通常意味着 host 未启动、网络未恢复或已死机。
- `qemu_dead`: ssh 不可达，且本地 qemu monitor socket 也不可探活，说明 qemu 进程本身大概率已经退出或崩溃。

## 结果保存

- `out/<run-id>/queue/`: 本轮跑过的全部输入样例副本。
- `out/<run-id>/crashes/`: 触发 crash 或非 0 返回的样例。
- `out/<run-id>/hangs/`: 触发 guest/host hang 的样例。
- `out/<run-id>/artifacts/<case-base>/`: 对应 case 的 `stdout`、`dmesg`、`status`，以及可访问时的 `host.log` / `serial.log`。
- `out/<run-id>/<case>.armed`: 执行前从 debugfs 抓到的控制块状态。
- `out/<run-id>/<case>.post`: 执行后从 debugfs 抓到的控制块状态。
- `out/<run-id>/restarts/history.log`: 自动重启历史。

如果本机装了 `socat` 或支持 `nc -U`，runner 会在 ssh 超时后探测 qemu monitor socket，辅助区分“guest hang”与“qemu dead”。

当前方案不再使用 `savevm/loadvm` 这类 VM 内部快照恢复。monitor 只用于探活和区分故障类型。

`summary.txt` 现在会直接输出 `case_id`、`func_id`、`fake_pkvm_*` 名字和最终状态，便于快速定位是哪条接口挂住。



vm_int
vcpu_create

vcpu_run

vcpu_run
randomcall
