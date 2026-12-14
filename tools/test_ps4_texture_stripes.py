#!/usr/bin/env python3
"""Compare streamed BC/ASTC uploads with full-image CPU decode on odd, clipped levels."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
text = (ROOT / 'runtime/nvn/vulkan/textures.c').read_text()
start = text.index('static void upload_decoded_stripes(')
body = text[start:text.index('\n}\n', start) + 3]
source = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "bc.h"
#include "astc.h"
#include "tegra.h"

typedef int VkCommandBuffer;
typedef struct { unsigned buf; uint64_t off; uint8_t *ptr; } VkSpan;
typedef struct { uint32_t width, height, depth; } Extent;
typedef struct { int32_t x, y, z; } Offset;
typedef struct { unsigned aspectMask, mipLevel, baseArrayLayer, layerCount; } Subresource;
typedef struct {
    uint64_t bufferOffset;
    unsigned bufferRowLength, bufferImageHeight;
    Subresource imageSubresource;
    Offset imageOffset;
    Extent imageExtent;
} VkBufferImageCopy;
typedef struct {
    int cpu_bc;
    int astc_bw, astc_bh;
    bool astc_srgb;
    uintptr_t image;
} TexBackend;

#define VK_IMAGE_ASPECT_COLOR_BIT 1
#define VK_IMAGE_LAYOUT_GENERAL 1
#define PS4_DECODED_STRIPE_BYTES 480u

static uint8_t staging[PS4_DECODED_STRIPE_BYTES];
static const unsigned staging_offset = 256;
static uint8_t observed[4096];
static unsigned calls, waits, reserved, next_row, expected_layer, expected_level, width, height, texel;
static bool pending;

static VkSpan vk_transient(uint64_t size, uint64_t align) {
    assert(size <= sizeof staging && align == 16 && !reserved);
    reserved++;
    return (VkSpan){7, staging_offset, staging};
}
static VkCommandBuffer vk_upload_cmd(void) { return 3; }
static void vk_submit_uploads_now(void) {
    assert(pending);
    pending = false;
    waits++;
}
static void rec_CmdCopyBufferToImage(VkCommandBuffer cb, unsigned buf, uintptr_t image, unsigned layout,
                                     unsigned n, const VkBufferImageCopy *r) {
    assert(!pending && cb == 3 && buf == 7 && image == 99 && layout == VK_IMAGE_LAYOUT_GENERAL && n == 1);
    assert(r->bufferOffset == staging_offset && r->imageOffset.x == 0 && r->imageOffset.z == 0);
    assert(r->imageSubresource.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT &&
           r->imageSubresource.mipLevel == expected_level && r->imageSubresource.baseArrayLayer == expected_layer &&
           r->imageSubresource.layerCount == 1);
    assert(r->imageOffset.y == (int32_t)next_row && r->imageExtent.width == width && r->imageExtent.depth == 1);
    assert(r->imageExtent.height && next_row + r->imageExtent.height <= height);
    for (unsigned y = 0; y < r->imageExtent.height; y++)
        memcpy(observed + (next_row + y) * width * texel, staging + y * r->bufferRowLength * texel, width * texel);
    next_row += r->imageExtent.height;
    calls++;
    pending = true;
}
"""
source += body
source += r"""
static void test(TexBackend b, unsigned source_w, unsigned source_h, unsigned bh, unsigned bw, unsigned clip_w, unsigned clip_h) {
    const unsigned wb = (source_w + bw - 1) / bw, hb = (source_h + bh - 1) / bh;
    const unsigned bpb = b.cpu_bc ? bc_block_bytes(b.cpu_bc) : 16;
    FormatInfo format = {.bpb = bpb, .bw = bw, .bh = bh};
    uint8_t blocks[1024], full[4096];
    for (unsigned i = 0; i < wb * hb * bpb; i++) blocks[i] = (uint8_t)(i * 73 + 21);
    texel = b.cpu_bc ? bc_texel_bytes(b.cpu_bc) : 4;
    if (b.cpu_bc) bc_decode(b.cpu_bc, blocks, source_w, source_h, full);
    else astc_decode_ldr(blocks, source_w, source_h, b.astc_bw, b.astc_bh, b.astc_srgb, full);
    calls = waits = next_row = reserved = 0;
    pending = false;
    width = clip_w;
    height = clip_h;
    expected_layer = 2;
    expected_level = 3;
    upload_decoded_stripes(&b, &format, (LevelLayout){.w = source_w, .h = source_h, .wb = wb, .hb = hb},
                           blocks, expected_layer, expected_level, clip_w, clip_h, texel);
    assert(calls > 1 && waits == calls - 1 && next_row == clip_h && reserved == 1);
    for (unsigned y = 0; y < clip_h; y++)
        assert(!memcmp(observed + y * clip_w * texel, full + y * source_w * texel, clip_w * texel));
}
int main(void) {
    test((TexBackend){.cpu_bc = BC1_RGBA, .image = 99}, 17, 19, 4, 4, 17, 19);
    test((TexBackend){.cpu_bc = BC6H_UFLOAT, .image = 99}, 11, 19, 4, 4, 7, 13);
    test((TexBackend){.astc_bw = 5, .astc_bh = 6, .astc_srgb = true, .image = 99}, 13, 21, 6, 5, 12, 17);
    return 0;
}
"""
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / 'stripes.c'
    exe = path.with_suffix('')
    path.write_text(source)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c17', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                    '-O2', '-I', str(ROOT / 'runtime/nvn'), str(path), str(ROOT / 'runtime/nvn/bc.c'),
                    str(ROOT / 'runtime/nvn/astc.c'), '-lm', '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print('PS4 bounded texture uploads match full BC1, BC6H and ASTC decode')
