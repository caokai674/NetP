/*
 * 验证 BTF 偏移量 bug 对 BPF 程序加载的影响
 */
#include <stdio.h>
#include <stdlib.h>
#include <bpf/libbpf.h>
#include <bpf/bpf.h>

static int libbpf_print(enum libbpf_print_level level,
                        const char *format, va_list args) {
    return vfprintf(stderr, format, args);
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: %s <bpf_object.o>\n", argv[0]);
        return 1;
    }
    
    libbpf_set_print(libbpf_print);
    
    struct bpf_object *obj = bpf_object__open(argv[1]);
    if (!obj) {
        fprintf(stderr, "Failed to open BPF object\n");
        return 1;
    }
    
    printf("BPF object opened successfully: %s\n", argv[1]);
    
    /* 尝试加载（不实际挂载） */
    int err = bpf_object__load(obj);
    if (err) {
        printf("\033[31mBPF object load FAILED: %d\033[0m\n", err);
    } else {
        printf("\033[32mBPF object loaded successfully\033[0m\n");
    }
    
    bpf_object__close(obj);
    return err ? 1 : 0;
}
