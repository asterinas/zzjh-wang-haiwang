# pKVM Low-Level Coverage 集成报告

## 1. 目标

本次工作的目标是将 pKVM low-level coverage bitmap 正式接入现有 fuzz 执行链路，使其不仅能在 hypervisor 侧产生覆盖率反馈，还能被：

- 宿主机批处理 runner 使用
- AFL/AFL++ 风格 fuzzer 使用

覆盖率来源限定为 pKVM low/hyp 侧，不再依赖 `pkvm_high.c` 的日志或文本 trace。

## 2. 集成范围

本次集成覆盖三层：

1. host 内单 case 执行器
2. 宿主机侧批处理 runner
3. AFL/AFL++ runner

## 3. 主要改动

### 3.1 host 内单 case 执行器接入 low-level coverage

文件：

- [`work/fuzz/host_run_case.sh`](/home/dell/paper/pkvm-ia/work/fuzz/host_run_case.sh)

新增能力：

- 执行前开启 `/sys/kernel/debug/pkvm/set_coverage`
- 执行前清零 `/sys/kernel/debug/pkvm/coverage_reset`
- 执行后读取 `/sys/kernel/debug/pkvm/coverage_bitmap`
- 保存为：
  - `<case>.coverage.bin`

这样每个 case 都会自动携带一份 low-level raw coverage bitmap。

### 3.2 宿主机侧 runner 接入 coverage union/diff

文件：

- [`work/fuzz/run.sh`](/home/dell/paper/pkvm-ia/work/fuzz/run.sh)

新增能力：

- 每轮运行初始化 `coverage.union.bin`
- 对每条 case 的 `coverage.bin` 与 union bitmap 做比较
- 统计：
  - `cov_new_bits`
  - `cov_total_bits`
  - `cov_new_bytes`
- 自动更新 union bitmap
- 将 coverage 文件和统计结果归档到 `artifacts/`

`summary.txt` 现在会新增 coverage 字段，例如：

```text
00-get-msr.case case_id=1 func_id=15 func=fake_pkvm_get_msr status=qemu_dead cov_new_bits=12 cov_total_bits=34 cov_new_bytes=5
```

### 3.3 AFL runner 从 trace 文本切换到 raw bitmap

文件：

- [`work/fuzz/afl_run_one.sh`](/home/dell/paper/pkvm-ia/work/fuzz/afl_run_one.sh)
- [`work/fuzz/afl_pkvm_runner.c`](/home/dell/paper/pkvm-ia/work/fuzz/afl_pkvm_runner.c)

改动前：

- 依赖 `vmexit_trace` 文本
- 用字符串 hash 的方式人为构造 AFL map

改动后：

- 直接读取 `/sys/kernel/debug/pkvm/coverage_bitmap`
- 保存到 `coverage_bitmap`
- `afl_pkvm_runner.c` 直接把 raw bitmap 混入 AFL shared memory

也就是说，AFL 现在看到的是 pKVM low-level bitmap，而不是外层日志文本。

## 4. 关键输出文件

### 4.1 普通 runner 输出

每条 case 现在新增：

- `<case>.coverage.bin`
- `<case>.coverage.stats`

每轮运行新增：

- `coverage.union.bin`

### 4.2 AFL runner 输出

每条 AFL 执行现在可生成：

- `coverage_bitmap`
- `case_coverage.bin`

其中 `coverage_bitmap` 会被 `afl_pkvm_runner.c` 直接喂给 AFL map。

## 5. 使用方式

### 5.1 普通批处理 runner

```sh
PKVM_FUZZ_COVERAGE_ENABLE=1 \
PKVM_FUZZ_COVERAGE_BITMAP_SIZE=8192 \
sh work/fuzz/run.sh
```

### 5.2 AFL/AFL++ runner

```sh
make -C work pkvm-afl-runner
PKVM_AFL_ROOT=/home/dell/paper/pkvm-ia/work \
./work/fuzz/afl/pkvm-afl-runner work/fuzz/afl/in/00-get-msr.case
```

## 6. 验证结果

本次已完成的验证：

### 6.1 Shell 脚本语法检查

已通过：

- [`work/fuzz/host_run_case.sh`](/home/dell/paper/pkvm-ia/work/fuzz/host_run_case.sh)
- [`work/fuzz/run.sh`](/home/dell/paper/pkvm-ia/work/fuzz/run.sh)
- [`work/fuzz/afl_run_one.sh`](/home/dell/paper/pkvm-ia/work/fuzz/afl_run_one.sh)

### 6.2 AFL runner 编译检查

已通过：

```sh
cc -O2 -Wall -Wextra -o /tmp/pkvm-afl-runner-test work/fuzz/afl_pkvm_runner.c
```

### 6.3 说明

本次在当前环境中主要完成了：

- 代码集成
- 接口打通
- 静态验证

尚未在本报告中附带完整的长时间 fuzz 实测结果，因此本报告更准确地描述为：

> 已完成 low-level coverage 到 runner 与 AFL runner 的正式接入，并完成静态验证；后续可直接基于该链路开展 coverage-guided fuzz。

## 7. 当前效果

经过本次改动，现有 fuzz 工程已从：

- 文本 trace 驱动

推进为：

- pKVM low-level raw bitmap 驱动

这意味着后续 fuzz 工具的样例保留与调度可以真正基于 hypervisor 覆盖率变化，而不是仅依赖日志差异或异常状态。

## 8. 下一步建议

后续建议继续推进三项：

1. 把 `cov_new_bits > 0` 的 case 单独纳入 favored queue
2. 给高价值 low-level 模块继续补 coverage 点
3. 对 raw bitmap 增加简单统计工具，例如 bit count / heat map / per-func 命中摘要
