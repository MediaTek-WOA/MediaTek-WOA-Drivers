/*
 * Minimal Windows ARM64 test for mtkmali.sys Phase 2B.
 *
 * Opens \\.\MtkMali0, creates a VM and BOs, binds them, creates one CSG/CS
 * group, submits a Valhall v10 compute shader and waits for completion.
 * Expected result: out[0..15] = 0xdead0000..0xdead000f.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include "mtkmali_uapi.h"

#ifndef NULL
#define NULL ((void *)0)
#endif

typedef void *HANDLE;
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#define GENERIC_READ     0x80000000u
#define GENERIC_WRITE    0x40000000u
#define FILE_SHARE_READ  0x00000001u
#define FILE_SHARE_WRITE 0x00000002u
#define OPEN_EXISTING    3u
#define STD_OUTPUT_HANDLE ((uint32_t)-11)

__declspec(dllimport) HANDLE __stdcall CreateFileW(
    const uint16_t *Name, uint32_t Access, uint32_t Share, void *Security,
    uint32_t Disposition, uint32_t Flags, HANDLE Template);
__declspec(dllimport) int __stdcall DeviceIoControl(
    HANDLE Device, uint32_t Code, void *InBuf, uint32_t InSize,
    void *OutBuf, uint32_t OutSize, uint32_t *BytesReturned, void *Overlapped);
__declspec(dllimport) int __stdcall CloseHandle(HANDLE Handle);
__declspec(dllimport) HANDLE __stdcall GetStdHandle(uint32_t Index);
__declspec(dllimport) int __stdcall WriteFile(
    HANDLE Handle, const void *Buf, uint32_t Len, uint32_t *Written, void *Overlapped);
__declspec(dllimport) uint32_t __stdcall GetLastError(void);
__declspec(dllimport) void __stdcall ExitProcess(uint32_t Code);

static HANDLE gOut;

static void zero_mem(void *dst, uint64_t n)
{
    volatile uint8_t *p = (volatile uint8_t *)dst;
    while (n-- != 0) {
        *p++ = 0;
    }
}

static char *put_str(char *p, const char *s)
{
    while (*s != '\0') {
        *p++ = *s++;
    }
    *p = '\0';
    return p;
}

static char *put_dec(char *p, uint64_t v)
{
    char tmp[24];
    unsigned n = 0;
    if (v == 0) {
        *p++ = '0';
        *p = '\0';
        return p;
    }
    while (v != 0) {
        tmp[n++] = (char)('0' + (v % 10ULL));
        v /= 10ULL;
    }
    while (n != 0) {
        *p++ = tmp[--n];
    }
    *p = '\0';
    return p;
}

static char *put_hex(char *p, uint64_t v, unsigned nibbles)
{
    static const char hx[] = "0123456789ABCDEF";
    unsigned i;
    for (i = 0; i < nibbles; i++) {
        unsigned shift = (nibbles - 1U - i) * 4U;
        *p++ = hx[(v >> shift) & 0xFULL];
    }
    *p = '\0';
    return p;
}

static void print_line(char *buf)
{
    uint32_t len = 0;
    uint32_t written = 0;
    while (buf[len] != '\0') {
        len++;
    }
    if (len != 0) {
        WriteFile(gOut, buf, len, &written, NULL);
    }
    WriteFile(gOut, "\r\n", 2, &written, NULL);
}

static void print_status(const char *what, int ok, uint64_t value)
{
    char b[256];
    char *p = b;
    p = put_str(p, "mtkmali_test: ");
    p = put_str(p, what);
    p = put_str(p, ok ? " ok=" : " FAIL=");
    p = put_dec(p, value);
    print_line(b);
}

static int do_ioctl(HANDLE dev, uint32_t code, void *buf, uint32_t len, const char *what)
{
    uint32_t ret = 0;
    if (!DeviceIoControl(dev, code, buf, len, buf, len, &ret, NULL)) {
        char b[256];
        char *p = b;
        p = put_str(p, "mtkmali_test: IOCTL ");
        p = put_str(p, what);
        p = put_str(p, " FAIL winerr=");
        p = put_dec(p, (uint64_t)GetLastError());
        p = put_str(p, " ret=");
        p = put_dec(p, (uint64_t)ret);
        print_line(b);
        return -1;
    }
    return 0;
}

static int create_bo(HANDLE dev, uint64_t size, uint32_t *out_handle,
                     uint64_t *out_user_va, uint64_t *out_size)
{
    MTKMALI_BO_CREATE bc;
    MTKMALI_BO_MMAP_OFFSET bm;

    zero_mem(&bc, sizeof(bc));
    bc.size = size;
    if (do_ioctl(dev, MTKMALI_IOCTL_BO_CREATE, &bc, sizeof(bc), "BO_CREATE") != 0) {
        return -1;
    }
    zero_mem(&bm, sizeof(bm));
    bm.handle = bc.handle;
    if (do_ioctl(dev, MTKMALI_IOCTL_BO_MMAP_OFFSET, &bm, sizeof(bm), "BO_MMAP_OFFSET") != 0) {
        return -1;
    }
    *out_handle = bc.handle;
    *out_user_va = bm.user_va;
    *out_size = bm.size;
    print_status("BO_CREATE/MMAP handle", 1, bc.handle);
    return 0;
}

static int bind_bo(HANDLE dev, uint32_t vm_id, uint32_t bo_handle,
                   uint64_t gpu_va, uint64_t size, uint32_t op_flags)
{
    MTKMALI_VM_BIND vb;
    zero_mem(&vb, sizeof(vb));
    vb.vm_id = vm_id;
    vb.op_flags = op_flags;
    vb.bo_handle = bo_handle;
    vb.bo_offset = 0;
    vb.va = gpu_va;
    vb.size = size;
    return do_ioctl(dev, MTKMALI_IOCTL_VM_BIND, &vb, sizeof(vb), "VM_BIND");
}

static volatile uint8_t *ptr64(uint64_t va)
{
    return (volatile uint8_t *)(uintptr_t)va;
}

static void bo_wr32(volatile uint8_t *base, uint32_t off, uint32_t v)
{
    *(volatile uint32_t *)(base + off) = v;
}

static void bo_wr64(volatile uint8_t *base, uint32_t off, uint64_t v)
{
    *(volatile uint64_t *)(base + off) = v;
}

static uint32_t bo_rd32(volatile uint8_t *base, uint32_t off)
{
    return *(volatile uint32_t *)(base + off);
}

static void barrier_user(void)
{
    __asm__ volatile("dsb sy" ::: "memory");
}

#define GPU_VA_SHADER  0x0000000200000000ULL
#define GPU_VA_SCRATCH 0x0000000200010000ULL
#define GPU_VA_CMD     0x0000000200020000ULL

static int run_test(HANDLE dev)
{
    MTKMALI_DEV_QUERY q;
    MTKMALI_GPU_INFO gpu;
    MTKMALI_CSIF_INFO csif;
    MTKMALI_VM_CREATE vmc;
    MTKMALI_VM_DESTROY vmd;
    MTKMALI_GROUP_CREATE gc;
    MTKMALI_GROUP_DESTROY gd;
    MTKMALI_GROUP_SUBMIT gs;
    MTKMALI_SYNCOBJ_WAIT sw;
    MTKMALI_GROUP_GET_STATE gst;
    MTKMALI_BO_DESTROY bd;
    uint32_t bo_shader = 0, bo_scratch = 0, bo_cmd = 0;
    uint64_t shader_u = 0, scratch_u = 0, cmd_u = 0;
    uint64_t sz_shader = 0, sz_scratch = 0, sz_cmd = 0;
    uint32_t vm_id = 0, group_handle = 0;
    uint32_t stream_size = 0;
    uint32_t seq = 0;
    volatile uint8_t *shader;
    volatile uint8_t *scratch;
    volatile uint8_t *cmd;
    uint32_t n = 0;
    uint32_t i;
    uint32_t matched = 0;
    int result = -1;
    char b[384];
    char *p;

    /* DEV_QUERY GPU_INFO */
    zero_mem(&q, sizeof(q));
    q.type = MTKMALI_DEV_QUERY_GPU_INFO;
    q.size = (uint32_t)sizeof(MTKMALI_GPU_INFO);
    if (do_ioctl(dev, MTKMALI_IOCTL_DEV_QUERY, &q, sizeof(q), "DEV_QUERY(GPU_INFO)") != 0) {
        return -1;
    }
    gpu = q.data.gpu_info;
    p = b;
    p = put_str(p, "mtkmali_test: GPU_ID=0x");
    p = put_hex(p, gpu.gpu_id, 8);
    p = put_str(p, " CSF_ID=0x");
    p = put_hex(p, gpu.csf_id, 8);
    p = put_str(p, " MMU=0x");
    p = put_hex(p, gpu.mmu_features, 8);
    p = put_str(p, " AS=0x");
    p = put_hex(p, gpu.as_present, 4);
    p = put_str(p, " SHADER=0x");
    p = put_hex(p, gpu.shader_present, 16);
    p = put_str(p, " TILER=0x");
    p = put_hex(p, gpu.tiler_present, 16);
    print_line(b);
    if (gpu.gpu_id != 0xA8670004u) {
        print_line("mtkmali_test: FAIL unexpected GPU_ID");
        return -1;
    }

    /* DEV_QUERY CSIF_INFO */
    zero_mem(&q, sizeof(q));
    q.type = MTKMALI_DEV_QUERY_CSIF_INFO;
    q.size = (uint32_t)sizeof(MTKMALI_CSIF_INFO);
    if (do_ioctl(dev, MTKMALI_IOCTL_DEV_QUERY, &q, sizeof(q), "DEV_QUERY(CSIF_INFO)") != 0) {
        return -1;
    }
    csif = q.data.csif_info;
    p = b;
    p = put_str(p, "mtkmali_test: CSG_SLOTS=");
    p = put_dec(p, csif.csg_slot_count);
    p = put_str(p, " CS_SLOTS=");
    p = put_dec(p, csif.cs_slot_count);
    p = put_str(p, " CS_REGS=");
    p = put_dec(p, csif.cs_reg_count);
    p = put_str(p, " SBS=");
    p = put_dec(p, csif.scoreboard_slot_count);
    print_line(b);

    /* VM_CREATE */
    zero_mem(&vmc, sizeof(vmc));
    vmc.user_va_range = 0;
    if (do_ioctl(dev, MTKMALI_IOCTL_VM_CREATE, &vmc, sizeof(vmc), "VM_CREATE") != 0) {
        return -1;
    }
    vm_id = vmc.id;
    p = b;
    p = put_str(p, "mtkmali_test: VM_CREATE id=");
    p = put_dec(p, vm_id);
    p = put_str(p, " user_range=0x");
    p = put_hex(p, vmc.user_va_range, 16);
    print_line(b);

    /* BOs */
    if (create_bo(dev, 4096, &bo_shader, &shader_u, &sz_shader) != 0) goto cleanup;
    if (create_bo(dev, 4096, &bo_scratch, &scratch_u, &sz_scratch) != 0) goto cleanup;
    if (create_bo(dev, 4096, &bo_cmd, &cmd_u, &sz_cmd) != 0) goto cleanup;
    shader = ptr64(shader_u);
    scratch = ptr64(scratch_u);
    cmd = ptr64(cmd_u);
    zero_mem((void *)shader, 4096);
    zero_mem((void *)scratch, 4096);
    zero_mem((void *)cmd, 4096);

    /* Shader BO at offset 0: 3-instruction Valhall v10 compute shader. */
    bo_wr64(shader, 0, 0x01a3c00020273c80ULL);
    bo_wr64(shader, 8, 0x00a0c20000007c82ULL);
    bo_wr64(shader, 16, 0x7861420218000040ULL);

    /* Scratch BO: SPD @0x100, TSD @0x140, FAU @0x180, out @0x200 */
    {
        uint64_t spd_va = GPU_VA_SCRATCH + 0x100ULL;
        uint64_t tsd_va = GPU_VA_SCRATCH + 0x140ULL;
        uint64_t fau_va = GPU_VA_SCRATCH + 0x180ULL;
        uint64_t out_va = GPU_VA_SCRATCH + 0x200ULL;

        bo_wr32(scratch, 0x100, 8u | (1u << 4)); /* Shader, Compute */
        bo_wr32(scratch, 0x104, 1u << 12);       /* Preload.R60 */
        bo_wr32(scratch, 0x108, (uint32_t)(GPU_VA_SHADER & 0xFFFFFFFFULL));
        bo_wr32(scratch, 0x10C, (uint32_t)(GPU_VA_SHADER >> 32));

        bo_wr32(scratch, 0x140, 0);
        bo_wr32(scratch, 0x144, 31);             /* WLS instances=NO_WORKGROUP_MEM */
        bo_wr32(scratch, 0x148, 0);
        bo_wr32(scratch, 0x14C, 0);

        bo_wr64(scratch, 0x180, out_va);         /* u0:u1 = out_va */
        bo_wr64(scratch, 0x188, 0xdead0000ULL);  /* u2 = magic */

        for (i = 0; i < 16U; i++) {
            bo_wr32(scratch, 0x200 + i * 4U, 0x55555555u);
        }
        /* Silence unused warnings for these addresses. */
        (void)spd_va;
        (void)tsd_va;
        (void)fau_va;
    }

    /* Command stream in cmd BO. */
    {
        uint64_t spd_va = GPU_VA_SCRATCH + 0x100ULL;
        uint64_t tsd_va = GPU_VA_SCRATCH + 0x140ULL;
        uint64_t fau_va = GPU_VA_SCRATCH + 0x180ULL;
        uint64_t fau_reg = (fau_va & 0x0000FFFFFFFFFFFFULL) | (2ULL << 56);
        uint64_t stream_addr_reg = 0;
        (void)stream_addr_reg;

        bo_wr64(cmd, n * 8U, (34ULL << 56) | 1ULL); n++; /* REQ_RESOURCE Compute */
        bo_wr64(cmd, n * 8U, (23ULL << 56) | (2ULL << 0) | (0ULL << 4)); n++; /* SET_SB_ENTRY */
        bo_wr64(cmd, n * 8U, (1ULL << 56) | (0ULL << 48) | 0ULL); n++; /* MOV48 r0 = 0 */
        bo_wr64(cmd, n * 8U, (2ULL << 56) | (8ULL << 48) | (fau_reg & 0xFFFFFFFFULL)); n++;
        bo_wr64(cmd, n * 8U, (2ULL << 56) | (9ULL << 48) | (fau_reg >> 32)); n++;
        bo_wr64(cmd, n * 8U, (1ULL << 56) | (16ULL << 48) | (spd_va & 0x0000FFFFFFFFFFFFULL)); n++;
        bo_wr64(cmd, n * 8U, (1ULL << 56) | (24ULL << 48) | (tsd_va & 0x0000FFFFFFFFFFFFULL)); n++;
        bo_wr64(cmd, n * 8U, (2ULL << 56) | (32ULL << 48) | 0ULL); n++;
        bo_wr64(cmd, n * 8U, (2ULL << 56) | (33ULL << 48) | (3ULL | (1ULL << 31))); n++;
        bo_wr64(cmd, n * 8U, (2ULL << 56) | (34ULL << 48) | 0ULL); n++;
        bo_wr64(cmd, n * 8U, (2ULL << 56) | (35ULL << 48) | 0ULL); n++;
        bo_wr64(cmd, n * 8U, (2ULL << 56) | (36ULL << 48) | 0ULL); n++;
        bo_wr64(cmd, n * 8U, (2ULL << 56) | (37ULL << 48) | 4ULL); n++;
        bo_wr64(cmd, n * 8U, (2ULL << 56) | (38ULL << 48) | 1ULL); n++;
        bo_wr64(cmd, n * 8U, (2ULL << 56) | (39ULL << 48) | 1ULL); n++;
        bo_wr64(cmd, n * 8U, (4ULL << 56) | (0ULL << 14) | 4ULL); n++; /* RUN_COMPUTE */
        bo_wr64(cmd, n * 8U, (3ULL << 56) | (0xFFULL << 16)); n++;     /* WAIT all sb */
        bo_wr64(cmd, n * 8U, (2ULL << 56) | (74ULL << 48) | 0ULL); n++;
        bo_wr64(cmd, n * 8U, (36ULL << 56) | (0ULL << 48) | (74ULL << 40) |
                              (1ULL << 9) | (3ULL << 4) | 3ULL); n++; /* FLUSH_CACHE2 */
        bo_wr64(cmd, n * 8U, (3ULL << 56) | (1ULL << 16)); n++;          /* WAIT slot 0 */
        bo_wr64(cmd, n * 8U, (47ULL << 56)); n++;                        /* ERROR_BARRIER */
        stream_size = (n * 8U + 63U) & ~63U;
    }
    barrier_user();

    /* VM_BIND the three BOs. */
    if (bind_bo(dev, vm_id, bo_shader, GPU_VA_SHADER, 4096,
                MTKMALI_VM_BIND_MAP_READONLY | MTKMALI_VM_BIND_MAP_UNCACHED) != 0) {
        goto cleanup;
    }
    if (bind_bo(dev, vm_id, bo_scratch, GPU_VA_SCRATCH, 4096,
                MTKMALI_VM_BIND_MAP_NOEXEC | MTKMALI_VM_BIND_MAP_UNCACHED) != 0) {
        goto cleanup;
    }
    if (bind_bo(dev, vm_id, bo_cmd, GPU_VA_CMD, 4096,
                MTKMALI_VM_BIND_MAP_READONLY | MTKMALI_VM_BIND_MAP_UNCACHED) != 0) {
        goto cleanup;
    }
    print_status("VM_BIND count", 1, 3);

    /* GROUP_CREATE: one queue, compute allowed on all shader cores. */
    zero_mem(&gc, sizeof(gc));
    gc.vm_id = vm_id;
    gc.max_compute_cores = 6;
    gc.max_fragment_cores = 6;
    gc.max_tiler_cores = 1;
    gc.priority = MTKMALI_GROUP_PRIORITY_LOW;
    gc.queue_count = 1;
    gc.compute_core_mask = gpu.shader_present;
    gc.fragment_core_mask = gpu.shader_present;
    gc.tiler_core_mask = gpu.tiler_present;
    gc.queues[0].priority = 0;
    gc.queues[0].ringbuf_size = 4096;
    if (do_ioctl(dev, MTKMALI_IOCTL_GROUP_CREATE, &gc, sizeof(gc), "GROUP_CREATE") != 0) {
        goto cleanup;
    }
    group_handle = gc.group_handle;
    p = b;
    p = put_str(p, "mtkmali_test: GROUP_CREATE handle=");
    p = put_dec(p, group_handle);
    p = put_str(p, " hw_group=");
    p = put_dec(p, gc.hw_group);
    print_line(b);

    /* GROUP_SUBMIT */
    zero_mem(&gs, sizeof(gs));
    gs.group_handle = group_handle;
    gs.queue_index = 0;
    gs.stream_size = stream_size;
    gs.latest_flush = 0;
    gs.stream_addr = GPU_VA_CMD;
    if (do_ioctl(dev, MTKMALI_IOCTL_GROUP_SUBMIT, &gs, sizeof(gs), "GROUP_SUBMIT") != 0) {
        goto cleanup;
    }
    seq = (uint32_t)gs.sequence;
    p = b;
    p = put_str(p, "mtkmali_test: GROUP_SUBMIT seq=");
    p = put_dec(p, gs.sequence);
    p = put_str(p, " stream_size=");
    p = put_dec(p, stream_size);
    print_line(b);

    /* SYNCOBJ_WAIT */
    zero_mem(&sw, sizeof(sw));
    sw.group_handle = group_handle;
    sw.queue_index = 0;
    sw.sequence = gs.sequence;
    sw.timeout_ms = 5000;
    if (do_ioctl(dev, MTKMALI_IOCTL_SYNCOBJ_WAIT, &sw, sizeof(sw), "SYNCOBJ_WAIT") != 0) {
        zero_mem(&gst, sizeof(gst));
        gst.group_handle = group_handle;
        (void)do_ioctl(dev, MTKMALI_IOCTL_GROUP_GET_STATE, &gst, sizeof(gst), "GROUP_GET_STATE");
        p = b;
        p = put_str(p, "mtkmali_test: group state=0x");
        p = put_hex(p, gst.state, 8);
        p = put_str(p, " fatal_queues=0x");
        p = put_hex(p, gst.fatal_queues, 8);
        print_line(b);
        goto cleanup;
    }
    p = b;
    p = put_str(p, "mtkmali_test: SYNCOBJ_WAIT completed=");
    p = put_dec(p, sw.completed_sequence);
    p = put_str(p, " timed_out=");
    p = put_dec(p, sw.timed_out);
    print_line(b);

    /* Read back compute shader output. */
    barrier_user();
    for (i = 0; i < 16U; i++) {
        uint32_t v = bo_rd32(scratch, 0x200 + i * 4U);
        if (v == 0xdead0000u + i) {
            matched++;
        }
    }
    p = b;
    p = put_str(p, "mtkmali_test: out[0..3]=0x");
    p = put_hex(p, bo_rd32(scratch, 0x200), 8);
    p = put_str(p, ",0x");
    p = put_hex(p, bo_rd32(scratch, 0x204), 8);
    p = put_str(p, ",0x");
    p = put_hex(p, bo_rd32(scratch, 0x208), 8);
    p = put_str(p, ",0x");
    p = put_hex(p, bo_rd32(scratch, 0x20C), 8);
    p = put_str(p, " out[12..15]=0x");
    p = put_hex(p, bo_rd32(scratch, 0x230), 8);
    p = put_str(p, ",0x");
    p = put_hex(p, bo_rd32(scratch, 0x234), 8);
    p = put_str(p, ",0x");
    p = put_hex(p, bo_rd32(scratch, 0x238), 8);
    p = put_str(p, ",0x");
    p = put_hex(p, bo_rd32(scratch, 0x23C), 8);
    p = put_str(p, " matched=");
    p = put_dec(p, matched);
    p = put_str(p, "/16");
    print_line(b);

    if (matched == 16U && sw.timed_out == 0U) {
        p = b;
        p = put_str(p, "mtkmali_test: PASS compute seq=");
        p = put_dec(p, seq);
        p = put_str(p, " matched=16/16");
        print_line(b);
        result = 0;
    } else {
        print_line("mtkmali_test: FAIL compute writeback mismatch");
        result = -1;
    }

cleanup:
    if (group_handle != 0U) {
        zero_mem(&gd, sizeof(gd));
        gd.group_handle = group_handle;
        if (do_ioctl(dev, MTKMALI_IOCTL_GROUP_DESTROY, &gd, sizeof(gd), "GROUP_DESTROY") != 0) {
            result = -1;
        } else {
            print_status("GROUP_DESTROY", 1, group_handle);
        }
    }
    if (vm_id != 0U) {
        zero_mem(&vmd, sizeof(vmd));
        vmd.id = vm_id;
        if (do_ioctl(dev, MTKMALI_IOCTL_VM_DESTROY, &vmd, sizeof(vmd), "VM_DESTROY") != 0) {
            result = -1;
        } else {
            print_status("VM_DESTROY", 1, vm_id);
        }
    }
    if (bo_shader != 0U) {
        zero_mem(&bd, sizeof(bd));
        bd.handle = bo_shader;
        if (do_ioctl(dev, MTKMALI_IOCTL_BO_DESTROY, &bd, sizeof(bd), "BO_DESTROY(shader)") != 0) result = -1;
    }
    if (bo_scratch != 0U) {
        zero_mem(&bd, sizeof(bd));
        bd.handle = bo_scratch;
        if (do_ioctl(dev, MTKMALI_IOCTL_BO_DESTROY, &bd, sizeof(bd), "BO_DESTROY(scratch)") != 0) result = -1;
    }
    if (bo_cmd != 0U) {
        zero_mem(&bd, sizeof(bd));
        bd.handle = bo_cmd;
        if (do_ioctl(dev, MTKMALI_IOCTL_BO_DESTROY, &bd, sizeof(bd), "BO_DESTROY(cmd)") != 0) result = -1;
    }
    return result;
}

void mainCRTStartup(void)
{
    HANDLE dev;
    int rc;

    gOut = GetStdHandle(STD_OUTPUT_HANDLE);
    print_line("mtkmali_test: opening \\\\.\\MtkMali0");
    dev = CreateFileW(
        (const uint16_t *)L"\\\\.\\MtkMali0",
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL, OPEN_EXISTING, 0, NULL);
    if (dev == INVALID_HANDLE_VALUE || dev == NULL) {
        char b[128];
        char *p = b;
        p = put_str(p, "mtkmali_test: CreateFile FAIL winerr=");
        p = put_dec(p, (uint64_t)GetLastError());
        print_line(b);
        ExitProcess(1);
    }
    print_line("mtkmali_test: device opened");
    rc = run_test(dev);
    CloseHandle(dev);
    if (rc == 0) {
        print_line("mtkmali_test: RESULT PASS");
        ExitProcess(0);
    }
    print_line("mtkmali_test: RESULT FAIL");
    ExitProcess(1);
}
