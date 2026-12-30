// s2probe: checks what a Switch 2 NRO may do, for the usf4-nx port.
// Writes sdmc:/s2probe.log. The last test faults on purpose and should resume.
#include <malloc.h>
#include <stdalign.h>
#include <stdio.h>
#include <stdlib.h>
#include <switch.h>

static FILE *g_log;
#define LOG(...) do { fprintf(g_log, __VA_ARGS__); fflush(g_log); fsdevCommitDevice("sdmc"); } while (0)

// Replaces libounce's weak exception entry. It uses no stack and no IPC: it counts
// the fault, makes the page writable again and resumes the faulting instruction.
u8 *g_page;
volatile u32 g_faults;

__asm__(
    ".section .text.__libnx_exception_entry, \"ax\", %progbits\n"
    ".global __libnx_exception_entry\n"
    ".type __libnx_exception_entry, %function\n"
    "__libnx_exception_entry:\n"
    "  mov  x0, #0xE400\n"            // 10 s in ns (0x2540BE400): a visible sign
    "  movk x0, #0x540B, lsl #16\n"   // that the fault reached this code
    "  movk x0, #0x2, lsl #32\n"
    "  svc  0xB\n"                   // svcSleepThread
    "  adrp x2, g_faults\n"
    "  ldr  w3, [x2, #:lo12:g_faults]\n"
    "  add  w3, w3, #1\n"
    "  str  w3, [x2, #:lo12:g_faults]\n"
    "  cmp  w3, #1\n"                // a second fault means resuming failed
    "  b.ne 1f\n"
    "  adrp x0, g_page\n"
    "  ldr  x0, [x0, #:lo12:g_page]\n"
    "  mov  x1, #0x1000\n"
    "  mov  w2, #3\n"                // Perm_Rw
    "  svc  0x2\n"                   // svcSetMemoryPermission
    "  cbnz w0, 1f\n"
    "  svc  0x28\n"                  // svcReturnFromException(0): retry the store
    "1: mov w0, #0xf801\n"
    "  svc  0x28\n"
    ".previous\n");

static void info(const char *name, u32 id)
{
    u64 v = 0;
    Result rc = svcGetInfo(&v, id, CUR_PROCESS_HANDLE, 0);
    LOG("%-22s %llu MiB (rc=0x%x)\n", name, (unsigned long long)(v >> 20), rc);
}

int main(void)
{
    g_log = fopen("sdmc:/s2probe.log", "w");
    if (!g_log) return 1;

    info("total memory", InfoType_TotalMemorySize);
    info("used memory", InfoType_UsedMemorySize);
    info("system resource", InfoType_SystemResourceSizeTotal);
    LOG("heap override          %llu MiB\n",
        (unsigned long long)(envHasHeapOverride() ? envGetHeapOverrideSize() >> 20 : 0));
    u64 cores = 0;
    svcGetInfo(&cores, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0);
    LOG("core mask              0x%llx\n", (unsigned long long)cores);

    // 1) Can the flat guest window be one heap block? 3 GiB needed.
    for (u64 gib = 4; gib >= 3; gib--) {
        void *p = memalign(0x1000, gib << 30);
        LOG("alloc %llu GiB: %s\n", (unsigned long long)gib, p ? "PASS" : "FAIL");
        free(p);
    }

    // 2) Can heap pages change permission (needed for GPU write watches)?
    g_page = memalign(0x1000, 0x1000);
    if (!g_page) return 1;
    g_page[0] = 1;
    Result rc = svcSetMemoryPermission((void *)g_page, 0x1000, Perm_R);
    LOG("set heap page read-only: rc=0x%x %s\n", rc, R_SUCCEEDED(rc) ? "PASS" : "FAIL");

    // 3) Is a write fault delivered to the program, and can it resume?
    if (R_SUCCEEDED(rc)) {
        LOG("writing to the read-only page now (10 s test)\n");
        *(volatile u8 *)g_page = 2;
        LOG("resumed: faults=%u value=%u -> %s\n", g_faults, g_page[0],
            g_faults == 1 && g_page[0] == 2 ? "PASS" : "FAIL");
    }
    fclose(g_log);
    return 0;
}
