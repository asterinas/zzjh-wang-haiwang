#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/kvm.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define KVM_X86_PKVM_PROTECTED_VM 28
#define DEFAULT_MEM_SIZE (2U << 20)
#define DEFAULT_MAX_EXITS 256U

struct options {
    const char *image_path;
    size_t mem_size;
    unsigned int max_exits;
};

static void usage(const char *prog)
{
    fprintf(stderr,
            "USAGE:\n"
            "  %s <guest-image>\n"
            "  %s --image <guest-image> [--max-exits N] [--mem-size BYTES]\n",
            prog, prog);
}

static int parse_u32(const char *s, unsigned int *out)
{
    char *end = NULL;
    unsigned long value;

    errno = 0;
    value = strtoul(s, &end, 0);
    if (errno || !end || *end != '\0' || value > UINT32_MAX) {
        return -1;
    }

    *out = (unsigned int)value;
    return 0;
}

static int parse_size(const char *s, size_t *out)
{
    char *end = NULL;
    unsigned long long value;

    errno = 0;
    value = strtoull(s, &end, 0);
    if (errno || !end || *end != '\0') {
        return -1;
    }

    *out = (size_t)value;
    return 0;
}

static int parse_options(int argc, char *argv[], struct options *opts)
{
    int i;

    memset(opts, 0, sizeof(*opts));
    opts->mem_size = DEFAULT_MEM_SIZE;
    opts->max_exits = DEFAULT_MAX_EXITS;

    if (argc == 2 && argv[1][0] != '-') {
        opts->image_path = argv[1];
        return 0;
    }

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--image")) {
            if (++i >= argc) {
                return -1;
            }
            opts->image_path = argv[i];
        } else if (!strcmp(argv[i], "--max-exits")) {
            if (++i >= argc || parse_u32(argv[i], &opts->max_exits) < 0) {
                return -1;
            }
        } else if (!strcmp(argv[i], "--mem-size")) {
            if (++i >= argc || parse_size(argv[i], &opts->mem_size) < 0) {
                return -1;
            }
        } else {
            return -1;
        }
    }

    return opts->image_path ? 0 : -1;
}

static int load_file(const char *path, void *dst, size_t mem_size, size_t *loaded)
{
    int img_fd;
    ssize_t r;
    size_t total = 0;

    img_fd = open(path, O_RDONLY);
    if (img_fd < 0) {
        fprintf(stderr, "can not open binary guest file: %d\n", errno);
        return -1;
    }

    while ((r = read(img_fd, (char *)dst + total, 4096)) > 0) {
        total += (size_t)r;
        if (total > mem_size) {
            fprintf(stderr, "guest image larger than guest memory: %zu > %zu\n",
                    total, mem_size);
            close(img_fd);
            return -1;
        }
    }

    close(img_fd);
    if (r < 0) {
        fprintf(stderr, "read guest image failed: %d\n", errno);
        return -1;
    }

    *loaded = total;
    return 0;
}

int main(int argc, char *argv[]) {
    int kvm_fd;
    int vm_fd;
    int vcpu_fd;
    void *mem;
    size_t image_size = 0;
    struct options opts;
    unsigned int exit_count = 0;

    if (parse_options(argc, argv, &opts) < 0) {
        usage(argv[0]);
        return 1;
    }

    if ((kvm_fd = open("/dev/kvm", O_RDWR)) < 0) {
        fprintf(stderr, "failed to open /dev/kvm: %d\n", errno);
        return 1;
    }

    if ((vm_fd = ioctl(kvm_fd, KVM_CREATE_VM, KVM_X86_PKVM_PROTECTED_VM)) < 0) {
        fprintf(stderr, "failed to create vm: %d\n", errno);
        return 1;
    }

    if ((mem = mmap(NULL, opts.mem_size, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0)) == MAP_FAILED) {
        fprintf(stderr, "mmap failed: %d\n", errno);
        return 1;
    }

    struct kvm_userspace_memory_region region;
    memset(&region, 0, sizeof(region));
    region.slot = 0;
    region.guest_phys_addr = 0;
    region.memory_size = opts.mem_size;
    region.userspace_addr = (uintptr_t)mem;
    if (ioctl(vm_fd, KVM_SET_USER_MEMORY_REGION, &region) < 0) {
        fprintf(stderr, "ioctl KVM_SET_USER_MEMORY_REGION failed: %d\n", errno);
        return 1;
    }

    if (load_file(opts.image_path, mem, opts.mem_size, &image_size) < 0) {
        return 1;
    }

    if ((vcpu_fd = ioctl(vm_fd, KVM_CREATE_VCPU, 0)) < 0) {
        fprintf(stderr, "can not create vcpu: %d\n", errno);
        return 1;
    }
    int kvm_run_mmap_size = ioctl(kvm_fd, KVM_GET_VCPU_MMAP_SIZE, 0);
    if (kvm_run_mmap_size < 0) {
        fprintf(stderr, "ioctl KVM_GET_VCPU_MMAP_SIZE: %d\n", errno);
        return 1;
    }
    struct kvm_run *run = (struct kvm_run *)mmap(NULL, kvm_run_mmap_size, PROT_READ | PROT_WRITE, MAP_SHARED, vcpu_fd, 0);
    if (run == MAP_FAILED) {
        fprintf(stderr, "mmap kvm_run: %d\n", errno);
        return 1;
    }

    struct kvm_regs regs;
    struct kvm_sregs sregs;
    if (ioctl(vcpu_fd, KVM_GET_SREGS, &(sregs)) < 0) {
        perror("can not get sregs\n");
        exit(1);
    }

#define CODE_START 0x0000

    sregs.cs.selector = CODE_START;
    sregs.cs.base = CODE_START * 16;
    sregs.ss.selector = CODE_START;
    sregs.ss.base = CODE_START * 16;
    sregs.ds.selector = CODE_START;
    sregs.ds.base = CODE_START * 16;
    sregs.es.selector = CODE_START;
    sregs.es.base = CODE_START * 16;
    sregs.fs.selector = CODE_START;
    sregs.fs.base = CODE_START * 16;
    sregs.gs.selector = CODE_START;

    if (ioctl(vcpu_fd, KVM_SET_SREGS, &sregs) < 0) {
        perror("can not set sregs");
        return 1;
    }

    regs.rflags = 2;
    regs.rip = 0;

    if (ioctl(vcpu_fd, KVM_SET_REGS, &(regs)) < 0) {
        perror("KVM SET REGS\n");
        return 1;
    }

    fprintf(stdout, "guest=%s image_size=%zu mem_size=%zu max_exits=%u\n",
            opts.image_path, image_size, opts.mem_size, opts.max_exits);

    for (;;) {
        int ret = ioctl(vcpu_fd, KVM_RUN, 0);
        if (ret < 0) {
            fprintf(stderr, "KVM_RUN failed: errno=%d\n", errno);
            return 1;
        }

        exit_count++;
        // if (opts.max_exits && exit_count > opts.max_exits) {
        //     fprintf(stdout, "exit_limit_reached=%u\n", opts.max_exits);
        //     break;
        // }

        switch (run->exit_reason) {
            case KVM_EXIT_IO:
                printf("IO port: %x, data: %x\n", run->io.port, *(int *)((char *)(run) + run->io.data_offset));
                break;
            case KVM_EXIT_SHUTDOWN:
                printf("exit_reason=shutdown exits=%u\n", exit_count);
                goto exit;
            case KVM_EXIT_HLT:
                printf("exit_reason=hlt exits=%u\n", exit_count);
                goto exit;
            case KVM_EXIT_INTERNAL_ERROR:
                fprintf(stderr, "exit_reason=internal_error suberror=%u exits=%u\n",
                        run->internal.suberror, exit_count);
                return 2;
            case KVM_EXIT_FAIL_ENTRY:
                fprintf(stderr, "exit_reason=fail_entry hardware=0x%llx exits=%u\n",
                        (unsigned long long)run->fail_entry.hardware_entry_failure_reason,
                        exit_count);
                return 3;
            case KVM_EXIT_DEBUG:
                fprintf(stdout, "exit_reason=debug exits=%u\n", exit_count);
                goto exit;
            default:
                fprintf(stdout, "exit_reason=%u exits=%u\n", run->exit_reason, exit_count);
                break;
        }
    }
exit:
    munmap(run, kvm_run_mmap_size);
    munmap(mem, opts.mem_size);
    close(vcpu_fd);
    close(vm_fd);
    close(kvm_fd);
    return 0;
}
