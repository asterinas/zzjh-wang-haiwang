# pKVM IA 接口模糊测试方案说明

## 1. 背景与目标

当前测试对象不是 guest 指令流本身，而是 pKVM IA host 内部对外暴露的一组 `pkvm` 接口，尤其是 `fake_pkvm_*` 对应的 hypervisor 调用路径。

现有环境基础如下：

- [`work/Makefile`](/home/dell/paper/pkvm-ia/work/Makefile) 通过 `make pkvm-run` 启动 pKVM host。
- [`work/test/kvm-vmm.c`](/home/dell/paper/pkvm-ia/work/test/kvm-vmm.c) 是用户态 VMM。
- [`work/test/guest.S`](/home/dell/paper/pkvm-ia/work/test/guest.S) 是极小固定 guest。
- `work/` 通过 `virtfs/9p` 共享到 host 内，实际挂载点为 `/mnt/shared`。

本方案的目标是：

1. 固定 guest，避免把 guest 本身当作 fuzz 输入。
2. 通过 host 侧控制面向 `fake_pkvm_*` 输入测试用例。
3. 自动批量执行 case，并保存样例、日志和状态。
4. 在 host/guest 卡死时进行检测、分类和自动恢复。
5. 为后续引入覆盖率反馈和更细粒度的接口建模预留入口。

## 2. 总体设计

### 2.1 设计原则

- guest 尽量保持稳定，只负责把执行流带入 KVM/pKVM 路径。
- fuzz 输入不再是 guest 二进制，而是 host 侧控制块。
- 每个 case 都应可保存、可复现、可归档。
- hang/crash 的检测与恢复放在外层宿主机完成，而不是依赖已经卡死的 host 自救。

### 2.2 当前方案结构

当前方案由三层组成：

1. host 内核中的 fuzz 控制面
2. host 内单 case 执行器
3. 外层宿主机批处理 runner

#### 2.2.1 host 内核 fuzz 控制面

在 [`work/pkvm_high.c`](/home/dell/paper/pkvm-ia/work/pkvm_high.c) 中增加了 debugfs 控制块：

- `/sys/kernel/debug/pkvm_fuzz/control`
- `/sys/kernel/debug/pkvm_fuzz/status`

当前控制字段包括：

- `enabled`
- `func_id`
- `seed`
- `flags`
- `repeat`
- `case_id`

其用途是用文本 case 驱动 `fake_pkvm_*` 调用，而不是直接修改 guest 指令。

#### 2.2.2 host 内单 case 执行器

[`work/fuzz/host_run_case.sh`](/home/dell/paper/pkvm-ia/work/fuzz/host_run_case.sh) 运行在 pKVM host 内，负责：

1. 检测并挂载共享目录
2. 挂载 debugfs
3. 将 case 写入 `pkvm_fuzz/control`
4. 保存执行前状态到 `*.armed`
5. 运行固定 guest
6. 保存执行后状态到 `*.post`
7. 提取本次新增 `dmesg`
8. 输出单 case 最终状态

#### 2.2.3 外层宿主机批处理 runner

[`work/fuzz/run.sh`](/home/dell/paper/pkvm-ia/work/fuzz/run.sh) 运行在外层宿主机，负责：

1. 通过 `ssh 127.0.0.1:2222` 驱动 pKVM host
2. 批量遍历 `corpus/*.case`
3. 保存 queue/crash/hang 样例
4. 在 hang 后执行 stop/start 恢复
5. 通过 qemu monitor socket 辅助区分 `guest_hang` 和 `qemu_dead`
6. 输出 `summary.txt` 和 `restarts/history.log`

## 3. 实现内容

### 3.1 固定 guest + 可控 VMM

[`work/test/kvm-vmm.c`](/home/dell/paper/pkvm-ia/work/test/kvm-vmm.c) 已支持：

- `--image <guest>`
- `--max-exits <N>`
- `--mem-size <BYTES>`

其作用是始终加载固定 guest，不再把 fuzz 输入当 guest 镜像执行。

当前 guest 为 [`work/test/guest.S`](/home/dell/paper/pkvm-ia/work/test/guest.S)，其行为非常简单：

- 向 `0x10` 端口循环输出递增值

这意味着 guest 本身可作为稳定驱动器，便于把问题聚焦到 host/pKVM 路径。

### 3.2 样例生成

[`work/fuzz/make_corpus.py`](/home/dell/paper/pkvm-ia/work/fuzz/make_corpus.py) 生成文本 case，例如：

```text
enabled=1
func_id=15
seed=0x1001
flags=0
repeat=1
case_id=1
```

当前 corpus 已包含若干接口样例，例如：

- `00-get-msr.case`
- `01-set-cr0.case`
- `02-set-segment.case`
- `03-vcpu-run.case`
- `04-load-mmu-pgd.case`
- `05-random-func.case`

### 3.3 结果归档

每轮结果保存在：

- [`work/fuzz/out/<run-id>/`](/home/dell/paper/pkvm-ia/work/fuzz)

目录结构包括：

- `queue/`：本轮跑过的全部 case
- `crashes/`：异常退出样例
- `hangs/`：hang 样例
- `artifacts/<case>/`：每条样例的日志和状态
- `restarts/history.log`：重启历史
- `summary.txt`：汇总结果

当前 `summary.txt` 已能输出：

- case 文件名
- `case_id`
- `func_id`
- 对应 `fake_pkvm_*` 名称
- 最终状态

### 3.4 hang/crash 检测

当前状态分类包括：

- `ok`
- `nonzero_exit`
- `crash_signature`
- `guest_timeout`
- `guest_hang`
- `host_timeout`
- `host_unreachable`
- `qemu_dead`
- `remote_error`

其中：

- host 内 `timeout vmm` 超时会被标为 `guest_timeout`
- 外层 ssh 超时后，runner 会探活 qemu monitor socket
- 若 monitor 可达，则更接近 `guest_hang`
- 若 monitor 不可达，则更接近 `qemu_dead`

### 3.5 自动恢复

恢复路径已统一为 `stop/start`，不再依赖 VM 内部 `savevm/loadvm` 快照。

当前重启流程为：

1. `pkvm-stop`
2. 等待 monitor socket 消失
3. 等待 ssh 端口关闭
4. `pkvm-run-bg`
5. 等待 monitor socket 出现
6. 等待 ssh 端口打开
7. 等待 host ssh 恢复

对应逻辑位于 [`work/fuzz/run.sh`](/home/dell/paper/pkvm-ia/work/fuzz/run.sh)。

### 3.6 qemu 启动参数增强

[`work/Makefile`](/home/dell/paper/pkvm-ia/work/Makefile) 已增加：

- qemu monitor socket
- qemu pidfile
- 串口输出
- `loglevel=8`
- `ignore_loglevel`
- `printk.devkmsg=on`

这样 `pr_info()` 级别日志更容易直接输出到串口终端，而不只停留在 `dmesg` 中。

## 4. 执行流程

### 4.1 手工单 case

在 host 内可以手工执行：

```sh
sh /mnt/shared/fuzz/host_run_case.sh \
  /mnt/shared/fuzz/corpus/00-get-msr.case \
  /mnt/shared/test/guest \
  /mnt/shared/fuzz/out/manual \
  50 \
  20
```

该方式适用于验证：

- debugfs 控制面是否生效
- case 是否能被成功 arm
- 单条 case 是否会触发目标接口

### 4.2 宿主机批量执行

在外层宿主机执行：

```sh
PKVM_FUZZ_SSH_USER=root \
PKVM_FUZZ_SSH_KEY=$HOME/.ssh/id_rsa \
PKVM_FUZZ_SHARE_DIR_REMOTE=/mnt/shared \
PKVM_FUZZ_GUEST_IMAGE_REMOTE=/mnt/shared/test/guest \
PKVM_FUZZ_GUEST_TIMEOUT=20 \
PKVM_FUZZ_SSH_TIMEOUT=40 \
PKVM_FUZZ_MONITOR_SOCKET=/home/dell/paper/pkvm-ia/work/qemu-monitor-socket \
PKVM_FUZZ_SUDO=sudo \
sh work/fuzz/run.sh
```

该方式适用于：

- 批量跑 corpus
- hang 后自动恢复
- 自动归档结果

## 5. 已完成验证

### 5.1 基础验证

已验证：

- `make -C work/test clean all` 可正常编译
- `host_run_case.sh` 和 `run.sh` shell 语法通过
- qemu monitor socket 可建立并探活
- 外层 runner 可自动收集 queue/hangs/artifacts/restarts

### 5.2 真实触发结果

已用 `00-get-msr.case` 验证到真实异常路径。

归档结果示例：

- [`work/fuzz/out/20260330-155345/summary.txt`](/home/dell/paper/pkvm-ia/work/fuzz/out/20260330-155345/summary.txt)
- [`work/fuzz/out/20260330-155345/restarts/history.log`](/home/dell/paper/pkvm-ia/work/fuzz/out/20260330-155345/restarts/history.log)

该次运行结果为：

- `00-get-msr.case case_id=1 func_id=15 func=fake_pkvm_get_msr status=qemu_dead`
- 之后 runner 成功记录 `action=restart-ok`

这说明当前自动化已经具备：

- 样例保存
- hang 分类
- 外层恢复

## 6. 发现的问题

当前方案能工作，但已经暴露出几个关键问题。

### 6.1 注入时机仍不够严格

理论目标应是：

- guest 先稳定进入运行状态
- 再注入 fuzz case

但当前实现中，case 是先写入 debugfs，再依赖 host 侧运行路径在后续时机消费。因此“输入 case 的时机”和“实际生效的时机”之间仍然不够显式。

这会导致：

- 不易证明 fuzz 输入一定发生在期望的运行阶段
- 对时序敏感接口的测试存在偏差

### 6.2 未 arm case 时仍会随机 fuzz

当前 [`work/pkvm_high.c`](/home/dell/paper/pkvm-ia/work/pkvm_high.c) 中仍保留了 fallback 路径：

- 当 `pkvm_fuzz_prepare_exec()` 失败时
- 会继续 `mutate(func_id)` 并调用 `random_call()`

这与“guest 应保持稳定，仅在指定 case 下 fuzz”这一目标冲突。

该问题已在真实日志中体现：

- `case_id=0`
- `pkvm random call func_id 80`
- `pkvm random call func_id 14`
- `pkvm random call func_id 30`

说明即使未显式下发 case，host 仍会自行随机调用 fake 接口。

### 6.3 过早访问 VMCS

当前日志中还出现了：

- `Unsupported vmexit reason 0x17`
- `vmread failed: field=681e`

其中 `0x17` 对应 `VMREAD`，`0x681e` 对应 `GUEST_RIP`。

这与调试代码中较早调用 `vmcs_readl(GUEST_RIP)` 的做法相符，说明当前调试/模糊逻辑中存在不安全的 VMCS 访问时机。

### 6.4 尚未接入覆盖率反馈

当前方案还没有真实覆盖率反馈，仍属于：

- case 驱动
- 日志/异常驱动
- hang 检测驱动

它能够发现明显 crash/hang，但还不能自动评估“新样例是否带来新覆盖”。

## 7. 原因分析

从最近一次完整日志看，当前主要问题并不是 guest 本身先出错，而是 host 侧 fuzz 调度过早且未完全受控。

现象链条如下：

1. guest 已经开始运行，能够输出 `IO port: 10, data: 0`
2. host 侧调试/随机 fuzz 逻辑继续执行
3. 未 arm case 时仍调用随机 `fake_pkvm_*`
4. 触发 `pkvm_access_idt_gdt` 等高风险路径
5. 最终出现 `exception 6`、RCU stall、qemu/hypervisor hang

因此，当前的主要矛盾不是“guest 跑不起来”，而是“fuzz 生效时机和启停条件控制得还不够严”。

## 8. 当前方案的价值

尽管还有缺口，当前工作已经完成了工程化的第一阶段：

1. 把“手工试验”变成了“可重复执行的自动化流程”
2. 把“串口观察”变成了“结果归档和状态分类”
3. 把“卡死后人工重启”变成了“宿主机侧自动恢复”
4. 把“随机试探”推进到了“debugfs case 驱动”

这为后续继续收敛成正式 fuzz 平台提供了基础。

## 9. 下一步计划

下一步建议按以下顺序推进。

### 9.1 修正当前控制流

优先修正两点：

1. 未 arm case 时完全禁止 fallback 随机 fuzz
2. 为 case 增加显式延迟触发机制，例如 `delay_runs`

这样才能真正满足“guest 先稳定运行，再注入测试用例”。

### 9.2 增加覆盖率反馈

推荐先做轻量反馈，而不是一开始就引入完整 KCOV。

可选方案：

- 按 `case_id + func_id` 统计命中接口
- 在关键接口入口打统一 trace/log
- 后续再逐步接入 KCOV 或其他覆盖率机制

### 9.3 对高风险接口单独建模

目前控制字段较简单，后续可以为高风险接口增加更细粒度参数，例如：

- `mutation_mask`
- `length_class`
- `stage`
- `delay_runs`

### 9.4 优化故障快速判定

当前 host 卡死后仍可能等待一段时间才被外层确认为 hang。后续可考虑：

- 识别更早的 fatal signature
- 对特定异常路径快速终止
- 缩短高风险接口的超时阈值

## 10. 汇报结论

本阶段已经完成 pKVM IA 接口 fuzz 的基础自动化框架，具备：

- 固定 guest 驱动
- debugfs case 注入
- 样例保存
- 异常分类
- 外层自动恢复

同时，验证中也确认了当前方案的两个核心问题：

- fuzz 输入生效时机还不够严格
- 未 arm case 时仍存在随机回退路径

因此，当前成果适合作为“第一阶段工程化原型”汇报，而不宜表述为“已完成严格可控的成熟 fuzz 平台”。更准确的表述应为：

> 已完成 pKVM IA 接口模糊测试的自动化执行与恢复框架，并验证可触发真实异常；下一阶段将重点收敛用例生效时机和覆盖率反馈能力。
