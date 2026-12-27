"""LSWTCS (ported from the LSW3 port, 2026-12-26): LSW_ZCULL=1 turns on ZCULL (coarse depth rejection before rasterised pixels are tested one by one) in nouveau's nvc0
driver, and LSW_COLORCOMP=1 picks the compressed memory kind for large 32-bit colour targets. Both default off.

nouveau never sets ZCULL up (region 0x3f = none). Register values and order follow deko3d (zlib licence, (C) 2018-2020 fincs:
source/maxwell/gpu_3d_base.cpp, gpu_3d_zcull.cpp, clear_buffers.mme), for the Switch's GM20B: 32x32 pixel alignment, 1024 pixels
per aliquot, 2048 aliquots. The channel's ZCULL save area is bound by the port (bo_guard.cpp, __wrap_nvGpuChannelCreate).
ZCULL holds the coarse depth of ONE target: it must be invalidated whenever another depth surface is bound, or when a depth
surface's memory changes other than through the 3D engine (new storage, copies, uploads: lsw_zcull_gen). Layered or too large
depth surfaces run without ZCULL. Applied after the other edits. Usage: python mesa_zcull_edits.py <mesa-src-dir>"""
import sys, os
root = sys.argv[1]
N = 'src/gallium/drivers/nouveau/nvc0/'

def edit(rel, pairs):
    p = os.path.join(root, rel)
    s = open(p, newline='').read()
    for old, new in pairs:
        if s.count(new) == 1:
            continue   # already applied
        assert s.count(old) == 1, (rel, s.count(old), old[:70])
        s = s.replace(old, new)
    open(p, 'w', newline='').write(s)

edit(N + 'nvc0_context.h', [
    ('/* nvc0_context.c */\n',
     '/* LSW3 (mesa_zcull_edits.py), nvc0_state_validate.c */\n'
     'extern unsigned lsw_zcull_gen;   /* bumped when depth memory may have changed outside the 3D engine */\n'
     'bool lsw_zcull_on(void);\n'
     'void lsw_zcull_target(struct nouveau_pushbuf *, uint64_t address, unsigned width, unsigned height, unsigned layers);\n'
     '\n/* nvc0_context.c */\n'),
])

edit(N + 'nvc0_state_validate.c', [
    ('#if 0\nstatic void\nnvc0_validate_zcull(',
     '''/* LSW3: mesa_zcull_edits.py */
#include <stdlib.h>
unsigned lsw_zcull_gen = 1;

bool
lsw_zcull_on(void)
{
   static int on = -1;
   if (on < 0) {
      const char *e = getenv("LSW_ZCULL");
      on = e && e[0] == '1';
   }
   return on;
}

/* Called with every depth target bind (at least 24 words of space needed). */
void
lsw_zcull_target(struct nouveau_pushbuf *push, uint64_t address, unsigned width, unsigned height, unsigned layers)
{
   static uint64_t cur_address;
   static unsigned cur_gen, cur_w, cur_h;
   const unsigned w = align(width, 32), h = align(height, 32);
   const unsigned aliquots = DIV_ROUND_UP(w * h, 1024);

   if (!lsw_zcull_on())
      return;
   if (layers != 1 || aliquots > 2048) {
      IMMED_NVC0(push, NVC0_3D(ZCULL_REGION), 0x3f);
      cur_address = 0;
      return;
   }
   IMMED_NVC0(push, NVC0_3D(ZCULL_REGION), 0);
   BEGIN_NVC0(push, SUBC_3D(0x07e0), 2);   /* size of the image / of a layer, in aliquots */
   PUSH_DATA (push, aliquots << 16);
   PUSH_DATA (push, aliquots);
   IMMED_NVC0(push, SUBC_3D(0x15c8), 2);   /* depth only, no stencil */
   BEGIN_NVC0(push, NVC0_3D(ZCULL_WIDTH), 3);
   PUSH_DATA (push, w);
   PUSH_DATA (push, h);
   PUSH_DATA (push, 1);
   IMMED_NVC0(push, NVC0_3D(ZCULL_WINDOW_OFFSET_X), 0);
   IMMED_NVC0(push, NVC0_3D(ZCULL_WINDOW_OFFSET_Y), 0);
   IMMED_NVC0(push, NVC0_3D(ZCULL_UNK07CC), 0);
   IMMED_NVC0(push, SUBC_3D(0x02e8), 0);
   if (cur_address != address || cur_gen != lsw_zcull_gen || cur_w != w || cur_h != h) {
      IMMED_NVC0(push, SUBC_3D(0x12c8), 0x19);   /* invalidate */
      cur_address = address;
      cur_gen = lsw_zcull_gen;
      cur_w = w;
      cur_h = h;
   }
}

#if 0
static void
nvc0_validate_zcull('''),
    ('      BEGIN_NVC0(push, NVC0_3D(ZETA_BASE_LAYER), 1);\n      PUSH_DATA (push, sf->base.u.tex.first_layer);\n',
     '      BEGIN_NVC0(push, NVC0_3D(ZETA_BASE_LAYER), 1);\n      PUSH_DATA (push, sf->base.u.tex.first_layer);\n'
     '      if (lsw_zcull_on()) {   /* LSW3: mesa_zcull_edits.py */\n'
     '         PUSH_SPACE(push, 32);\n'
     '         lsw_zcull_target(push, mt->base.address + sf->offset, sf->width, sf->height,\n'
     '                          sf->base.u.tex.first_layer + sf->depth);\n'
     '      }\n'),
])

edit(N + 'nvc0_screen.c', [
    ('   BEGIN_NVC0(push, NVC0_3D(ZCULL_REGION), 1); /* deactivate ZCULL */\n   PUSH_DATA (push, 0x3f);\n',
     '   BEGIN_NVC0(push, NVC0_3D(ZCULL_REGION), 1); /* deactivate ZCULL */\n   PUSH_DATA (push, 0x3f);\n'
     '   if (lsw_zcull_on()) {   /* LSW3: mesa_zcull_edits.py; the region is switched on with the first depth target */\n'
     '      IMMED_NVC0(push, NVC0_3D(ZCULL_UNK1968), 0x11);\n'
     '      IMMED_NVC0(push, NVC0_3D(ZCULL_TEST_MASK), 0);\n'
     '      BEGIN_NVC0(push, NVC0_3D(ZCULL_UNK0DD8), 1);\n'
     '      PUSH_DATA (push, 0xff000005);   /* stencil criterion: not equal, mask 0xff */\n'
     '   }\n'),
])

edit(N + 'nvc0_surface.c', [
    # The clear value tells ZCULL how to store the cleared state.
    ('      BEGIN_NVC0(push, NVC0_3D(CLEAR_DEPTH), 1);\n      PUSH_DATA (push, fui(depth));\n      mode |= NVC0_3D_CLEAR_BUFFERS_Z;\n   }\n\n   if (buffers & PIPE_CLEAR_STENCIL) {\n      BEGIN_NVC0(push, NVC0_3D(CLEAR_STENCIL), 1);\n      PUSH_DATA (push, stencil & 0xff);\n      mode |= NVC0_3D_CLEAR_BUFFERS_S;\n   }\n\n   if (mode) {',
     '      if (lsw_zcull_on()) {   /* LSW3: mesa_zcull_edits.py */\n'
     '         BEGIN_NVC0(push, NVC0_3D(ZCULL_UNK0DBC), 1);\n'
     '         PUSH_DATA (push, (depth < 0.5 ? 1 : 0) | ((depth == 0.0 || depth == 1.0) ? 0x10000 : 0));\n'
     '      }\n'
     '      BEGIN_NVC0(push, NVC0_3D(CLEAR_DEPTH), 1);\n      PUSH_DATA (push, fui(depth));\n      mode |= NVC0_3D_CLEAR_BUFFERS_Z;\n   }\n\n   if (buffers & PIPE_CLEAR_STENCIL) {\n      BEGIN_NVC0(push, NVC0_3D(CLEAR_STENCIL), 1);\n      PUSH_DATA (push, stencil & 0xff);\n      mode |= NVC0_3D_CLEAR_BUFFERS_S;\n   }\n\n   if (mode) {'),
    # A clear of a surface that is not the framebuffer's: no ZCULL for it, and forget what was stored.
    ('   BEGIN_NVC0(push, NVC0_3D(ZETA_ADDRESS_HIGH), 5);\n',
     '   if (lsw_zcull_on()) {   /* LSW3: mesa_zcull_edits.py */\n'
     '      IMMED_NVC0(push, NVC0_3D(ZCULL_REGION), 0x3f);\n'
     '      ++lsw_zcull_gen;\n'
     '   }\n'
     '   BEGIN_NVC0(push, NVC0_3D(ZETA_ADDRESS_HIGH), 5);\n'),
    ('   nv04_resource(dst)->status |= NOUVEAU_BUFFER_STATUS_GPU_WRITING;\n\n   if (m2mf) {\n',
     '   nv04_resource(dst)->status |= NOUVEAU_BUFFER_STATUS_GPU_WRITING;\n'
     '   if (util_format_is_depth_or_stencil(dst->format))\n'
     '      ++lsw_zcull_gen, nvc0->dirty_3d |= NVC0_NEW_3D_FRAMEBUFFER;   /* LSW3: mesa_zcull_edits.py */\n'
     '\n   if (m2mf) {\n'),
])

edit(N + 'nvc0_transfer.c', [
    ('   if (tx->base.usage & PIPE_TRANSFER_WRITE) {\n      for (i = 0; i < tx->nlayers; ++i) {\n',
     '   if (tx->base.usage & PIPE_TRANSFER_WRITE) {\n'
     '      if (util_format_is_depth_or_stencil(transfer->resource->format))\n'
     '         ++lsw_zcull_gen, nvc0->dirty_3d |= NVC0_NEW_3D_FRAMEBUFFER;   /* LSW3: mesa_zcull_edits.py */\n'
     '      for (i = 0; i < tx->nlayers; ++i) {\n'),
])

edit(N + 'nvc0_miptree.c', [
    ('#include "nvc0/nvc0_context.h"\n', '#include <stdlib.h>   /* getenv: mesa_zcull_edits.py */\n#include "nvc0/nvc0_context.h"\n'),
    ('   mt->base.address = mt->base.bo->offset;\n\n   NOUVEAU_DRV_STAT(nouveau_screen(pscreen), tex_obj_current_count, 1);\n',
     '   mt->base.address = mt->base.bo->offset;\n'
     '   if (util_format_is_depth_or_stencil(pt->format))\n'
     '      ++lsw_zcull_gen;   /* new storage may reuse an old address (LSW3: mesa_zcull_edits.py) */\n'
     '\n   NOUVEAU_DRV_STAT(nouveau_screen(pscreen), tex_obj_current_count, 1);\n'),
    ('         } else {\n            tile_flags = 0xfe;\n         }\n         break;\n      case 16:\n',
     '         } else {\n'
     '            static int cc = -1;   /* LSW3: mesa_zcull_edits.py */\n'
     '            if (cc < 0) { const char *e = getenv("LSW_COLORCOMP"); cc = e && e[0] == \'1\'; }\n'
     '            tile_flags = cc && compressed && mt->base.base.target != PIPE_TEXTURE_3D && mt->base.base.last_level == 0 &&\n'
     '                         (mt->base.base.bind & PIPE_BIND_RENDER_TARGET) && !(mt->base.base.bind & PIPE_BIND_SCANOUT) && mt->base.base.width0 >= 256 &&\n'
     '                         mt->base.base.height0 >= 128 ? 0xdb : 0xfe;\n'
     '         }\n         break;\n      case 16:\n'),
])
# colour compression: display buffers stay uncompressed (the system refuses them otherwise); 2D engine set up for compressed surfaces
edit('src/egl/drivers/switch/egl_switch.c', [
    ('    fb->template.bind = PIPE_BIND_RENDER_TARGET;\n    for (i = 0; i < NUM_BUFFERS; i ++)\n',
     '    fb->template.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SCANOUT;   /* LSW3: mesa_zcull_edits.py */\n    for (i = 0; i < NUM_BUFFERS; i ++)\n'),
])
edit(N + 'nvc0_screen.c', [
    ('#include "nvc0/nvc0_context.h"\n',
     '#include <stdlib.h>   /* getenv: mesa_zcull_edits.py, screen */\n#include "nvc0/nvc0_context.h"\n'),
    ('   BEGIN_NVC0(push, NVC0_2D(OPERATION), 1);\n',
     '   {  /* 2D engine: SetCompressionEnable, as deko3d does (LSW3: mesa_zcull_edits.py) */\n      const char *e = getenv("LSW_COLORCOMP");\n      if (e && e[0] == \'1\') {\n         BEGIN_NVC0(push, SUBC_2D(0x02d4), 1);\n         PUSH_DATA (push, 1);\n      }\n   }\n   BEGIN_NVC0(push, NVC0_2D(OPERATION), 1);\n'),
])
edit(N + 'nvc0_screen.c', [
    ('   IMMED_NVC0(push, NVC0_3D(ZETA_COMP_ENABLE),\n',
     '   {  /* no lossy colour reduction: it merges neighbouring pixels in compressed targets (deko3d: ColorReductionEnable 0; LSW3: mesa_zcull_edits.py) */\n      const char *e = getenv("LSW_COLORCOMP");\n      if (e && e[0] == \'1\')\n         IMMED_NVC0(push, SUBC_3D(0x0d9c), 0);\n   }\n   IMMED_NVC0(push, NVC0_3D(ZETA_COMP_ENABLE),\n'),
])
print('mesa_zcull_edits.py: ok')
