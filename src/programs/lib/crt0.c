// Program entry. The loader lays out the stack as if _start(argc,
// argv, envp) had just been called: a zero return address, then argc,
// argv and envp. The C calling convention passes arguments in
// registers, so a few instructions move them there before the C part
// runs, which keeps envp in environ for getenv and the spawn wrappers.
#include "ulib.h"

int main(int argc, char** argv);

char** environ;

__asm__(".text\n"
        ".globl _start\n"
        "_start:\n"
        "    mov 8(%rsp), %edi\n"    // argc
        "    mov 16(%rsp), %rsi\n"   // argv
        "    mov 24(%rsp), %rdx\n"   // envp
        "    jmp _start_c\n");        // with the zero return address still on the stack

void _start_c(int argc, char** argv, char** envp) __attribute__((used, noreturn));

void _start_c(int argc, char** argv, char** envp) {
    environ = envp;
    sys_exit(main(argc, argv));
}
