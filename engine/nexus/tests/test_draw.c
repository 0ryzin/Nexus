// SPDX-License-Identifier: GPL-3.0-or-later
// A draw from start to end through NEXUS's services, with libnx's client code: nvmap buffers for a
// colour target, the shader programs, a vertex stream, a constant buffer and a pushbuffer; an
// nvhost-as-gpu address space; an nvhost-gpu channel with the 3D class; then SUBMIT_GPFIFO of a
// pushbuffer that sets up the 3D engine and draws a triangle. NEXUS's command processor runs it, its
// shader compiler compiles the programs and its Vulkan renderer draws into the colour target in
// guest memory, which the test reads back. Runs where the harness found a Vulkan device (lavapipe in
// CI and in development workspaces: a software rasteriser, not GPU hardware); skipped otherwise.
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "switch/nvidia/ioctl.h"
#include "switch/services/nv.h"

u64 nx_buffer(void);
void nx_write(u64 addr, const void* src, size_t n);
void nx_read(u64 addr, void* dst, size_t n);
u32 nx_nv_buffer(u32 size, u64 addr);                // test_nv.c
int nx_has_renderer(void);                           // harness: a Vulkan renderer is attached
size_t nx_program(int which, u8* out, size_t cap);   // harness: 0 vertex, 1 pixel program (header + code)
const char* nx_renderer_device(void);

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; printf("FAIL " __VA_ARGS__); printf("\n"); } } while (0)

enum { W = 64, H = 32 };

static float Expected(u32 x, u32 y, int c) { // the triangle (-1,-1) (3,-1) (-1,3) with red, green, blue corners
    const float nx = (x + 0.5f - W / 2.0f) / (W / 2.0f), ny = (y + 0.5f - H / 2.0f) / (H / 2.0f);
    const float b1 = (nx + 1) / 4, b2 = (ny + 1) / 4, b0 = 1 - b1 - b2;
    return c == 0 ? b0 : c == 1 ? b1 : b2;
}

static u32 F(float f) { u32 u; memcpy(&u, &f, 4); return u; }

int nx_draw_tests(void) {
    if (!nx_has_renderer()) {
        printf("draw: skipped (no Vulkan device)\n");
        return 0;
    }
    printf("draw: Vulkan device %s\n", nx_renderer_device());
    // guest memory, each an nvmap object
    const u64 fb = nx_buffer() + 0xA0000, prog = nx_buffer() + 0xA4000, verts = nx_buffer() + 0xA6000, cbuf = nx_buffer() + 0xA8000,
              pbm = nx_buffer() + 0xAA000;
    const u32 id_fb = nx_nv_buffer(0x2000, fb), id_prog = nx_nv_buffer(0x1000, prog), id_verts = nx_nv_buffer(0x1000, verts),
              id_cbuf = nx_nv_buffer(0x1000, cbuf), id_pb = nx_nv_buffer(0x2000, pbm);
    CHECK(id_fb && id_prog && id_verts && id_cbuf && id_pb, "nvmap buffers");
    u32 map_fd = 0, as_fd = 0, ch = 0;
    CHECK(nvOpen(&map_fd, "/dev/nvmap") == 0 && nvOpen(&as_fd, "/dev/nvhost-as-gpu") == 0 && nvOpen(&ch, "/dev/nvhost-gpu") == 0, "open devices");
    CHECK(nvioctlNvhostAsGpu_InitializeEx(as_fd, 1, 0x10000) == 0, "address space");
    u64 g_fb = 0, g_prog = 0, g_verts = 0, g_cbuf = 0, g_pb = 0;
    CHECK(nvioctlNvhostAsGpu_MapBufferEx(as_fd, 0, -1, id_fb, 0x1000, 0, 0x2000, 0, &g_fb) == 0 &&
          nvioctlNvhostAsGpu_MapBufferEx(as_fd, 0, -1, id_prog, 0x1000, 0, 0x1000, 0, &g_prog) == 0 &&
          nvioctlNvhostAsGpu_MapBufferEx(as_fd, 0, -1, id_verts, 0x1000, 0, 0x1000, 0, &g_verts) == 0 &&
          nvioctlNvhostAsGpu_MapBufferEx(as_fd, 0, -1, id_cbuf, 0x1000, 0, 0x1000, 0, &g_cbuf) == 0 &&
          nvioctlNvhostAsGpu_MapBufferEx(as_fd, 0, -1, id_pb, 0x1000, 0, 0x2000, 0, &g_pb) == 0, "GPU mappings");
    CHECK(nvioctlChannel_SetNvmapFd(ch, map_fd) == 0 && nvioctlNvhostAsGpu_BindChannel(as_fd, ch) == 0, "channel bound");
    nvioctl_fence f = {0, 0};
    u64 obj = 0;
    CHECK(nvioctlChannel_AllocGpfifoEx2(ch, 0x800, 1, 0, 0, 0, 0, &f) == 0 && nvioctlChannel_AllocObjCtx(ch, NvClassNumber_3D, 0, &obj) == 0, "GPFIFO and 3D class");

    // programs: vertex at offset 0, pixel at 0x400 of the program region
    u8 code[0x400];
    size_t n = nx_program(0, code, sizeof code);
    nx_write(prog, code, n);
    n = nx_program(1, code, sizeof code);
    nx_write(prog + 0x400, code, n);
    // the triangle: position, colour
    const float v[3][8] = {{-1, -1, 0.5f, 1, 1, 0, 0, 0}, {3, -1, 0.5f, 1, 0, 1, 0, 0}, {-1, 3, 0.5f, 1, 0, 0, 1, 0}};
    nx_write(verts, v, sizeof v);
    const float cb[4] = {0, 0, 0.25f, 0}; // the pixel program's alpha: constant buffer 3, word 2
    nx_write(cbuf, cb, sizeof cb);
    u8 clear[W * H * 4];
    memset(clear, 0x5A, sizeof clear);
    nx_write(fb, clear, sizeof clear);

#define INC(m, n) ((1u << 29) | ((u32)(n) << 16) | ((m) / 4))
#define HI(a) ((u32)((a) >> 32))
#define LO(a) ((u32)(a))
    const u64 vlim = g_verts + sizeof v - 1;
    const u32 f32x4 = (1u << 21) | (7u << 27);
    const u32 pb[] = {
        INC(0x000, 1), NvClassNumber_3D,
        INC(0x1608, 2), HI(g_prog), LO(g_prog),                       // SET_PROGRAM_REGION_A/B
        INC(0x2040, 1), 1u | (1u << 4), INC(0x2044, 1), 0, INC(0x2050, 1), 0,          // stage 1: vertex B, group 0
        INC(0x2140, 1), 1u | (5u << 4), INC(0x2144, 1), 0x400, INC(0x2150, 1), 4,      // stage 5: pixel, group 4
        INC(0x2380, 3), 0x100, HI(g_cbuf), LO(g_cbuf), INC(0x2490, 1), 1u | (3u << 4), // constant buffer: group 4, slot 3
        INC(0x1160, 2), 0u | f32x4, (16u << 7) | f32x4,                // attributes 0 and 1 from stream 0
        INC(0x1C00, 3), 32u | (1u << 12), HI(g_verts), LO(g_verts),    // stream 0: stride 32, enabled, address
        INC(0x1F00, 2), HI(vlim), LO(vlim),                            // stream 0 limit
        INC(0x037C, 1), 1, INC(0x192C, 1), 1, INC(0x193C, 1), 1,       // raster on, viewport transform, clip control
        INC(0x0D7C, 1), 1,                                             // SET_VIEWPORT_Z_CLIP: depth 0..w
        INC(0x0A00, 6), F(W / 2.0f), F(H / 2.0f), F(1.0f), F(W / 2.0f), F(H / 2.0f), F(0.0f),
        INC(0x0FF4, 2), (u32)W << 16, (u32)H << 16,                    // surface clip
        INC(0x1A00, 1), 0x1111,                                        // write RGBA
        INC(0x121C, 1), 1,                                             // CT_SELECT: one target
        INC(0x0800, 6), HI(g_fb), LO(g_fb), W * 4, H, 0xD5, 1u << 12,  // target 0: pitch A8B8G8R8
        INC(0x1618, 1), 4, INC(0x0D74, 1), 0, INC(0x0D78, 1), 3, INC(0x1614, 1), 0, // triangles: 3 vertices
    };
#undef INC
#undef HI
#undef LO
    nx_write(pbm, pb, sizeof pb);
    nvioctl_gpfifo_entry e;
    e.desc = (g_pb & 0xFFFFFFFC) | (((g_pb >> 32) & 0xFF) << 32) | ((u64)(sizeof pb / 4) << 42);
    nvioctl_fence done = {0, 0};
    CHECK(nvioctlChannel_SubmitGpfifo(ch, &e, 1, 2, &done) == 0 && done.id == f.id, "SUBMIT_GPFIFO of the draw");
    u8 px[W * H * 4];
    nx_read(fb, px, sizeof px);
    int bad = 0;
    for (u32 y = 0; y < H; ++y)
        for (u32 x = 0; x < W; ++x) {
            const u8* p = &px[(y * W + x) * 4];
            for (int c = 0; c < 3; ++c) if (fabsf(p[c] - Expected(x, y, c) * 255.0f) > 1.01f) ++bad;
            if (p[3] != 64) ++bad;
        }
    CHECK(bad == 0, "the triangle's pixels in guest memory (%d components differ)", bad);
    printf("draw: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
