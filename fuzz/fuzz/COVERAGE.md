# pKVM Hypervisor Coverage Notes



fuzz 目标是 pKVM hypervisor 侧的接口路径，而不是普通 host kernel 代码。覆盖率反馈也应该尽量反映 hyp 侧执行情况，否则 AFL/AFL++ 看到的只是外层 runner、VMM 或 host KVM 的路径变化，无法有效指导 hypervisor fuzz。


## 为什么不能直接用 KCOV

KCOV 主要服务于普通 Linux kernel 代码覆盖率收集。它依赖当前 task 的 `kcov` 上下文，在内核编译插桩后由运行线程把覆盖信息写入 task 关联的 coverage buffer。这个模型对 pKVM hypervisor 不直接适用。

主要限制如下：

- **地址空间不同**：hyp 有自己的地址转换和内存访问规则。KCOV buffer 通常是 host kernel/user 协作维护的内存，不能假设 hyp 可以安全、直接、长期写入。
- **插桩运行时不可用**：KCOV 插桩依赖 kernel runtime 支持，例如记录 PC、写 buffer、处理 task 状态。hyp 侧代码路径通常不能直接调用这些 host kernel 辅助逻辑。
- **安全边界不应被覆盖率机制破坏**：pKVM 的设计目标是限制 host 对 protected VM/hyp 状态的访问。直接复用 host KCOV buffer 可能引入新的共享内存和信任边界问题。

因此，host 侧 KCOV 最多能帮助观察 host KVM/VMM/runner 的代码路径，不能作为 pKVM hypervisor 源码覆盖率的可靠反馈。


### 函数级 coverage bitmap

在 hyp 侧关键函数入口设置轻量级打点，例如 hypercall handler、VM/MMU、share/unshare、APIC/interrupt 相关函数。每个函数对应 bitmap 中的一个 bit。


- `handle_kvm_call`
- `pkvm_vcpu_handle_kvm_call`
- `pkvm_vm_mmu_map`
- `pkvm_vm_mmu_unmap`
- `__pkvm_host_share_hyp`
- `__pkvm_host_unshare_hyp`
- `pkvm_load_eoi_exitmap`
- APIC/interrupt/MCE 相关 handler



### 编译期插桩改造

尝试使用编译器插桩，例如 `-fsanitize-coverage=trace-pc-guard`，并为 hyp 侧实现独立的 `trace_pc_guard` runtime。




