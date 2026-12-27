/* A jump target is local to its calling thread. A worker never jumps to
 * its parent's stack. Library calls outside a program retain fatal traps. */
#include <setjmp.h>
static _Thread_local jmp_buf *extc_boundary;

static _Noreturn void extc_fail(void) {
    if (extc_boundary) longjmp(*extc_boundary, 1);
    exit(1);
}
