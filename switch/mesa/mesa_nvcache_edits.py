"""LSWTCS: hook around nouveau's code generator, so finished Maxwell code can be kept on the SD card.

Mesa 20.1's own disk cache (and its GL program binaries) stop at TGSI: nv50_ir_generate_code still runs for every
shader at every boot. nvc0_program_translate now asks the application first: lsw_nvcache_get(key) may return the
result of an earlier run, lsw_nvcache_put(key, blob, generate_us) is offered every fresh one. Which shaders are worth
storing (slow to generate, quicker to read) is the application's decision (switch/source/nv_cache.cpp). Both are weak:
without them nothing changes.

Blob: struct nv50_ir_prog_info as the generator left it (pointers cleared), the code before relocation, the relocation
table, the fixup table with its function pointers replaced by 1 = interpApply, 2 = selpFlip (gm107 emitter; anything
else is not stored). Key: SHA-1 of the format version, sizeof(info), the
NV50_MUL_ZERO_WINS option, every input field of info and the TGSI tokens.
Compute programs are left out (their symbol table is separate). Bump LSW_NVCACHE_VERSION when an edit changes the
generated code. Applied after the other edits. Usage: python mesa_nvcache_edits.py <mesa-src-dir>"""
import sys, os
root = sys.argv[1]

def edit(rel, pairs):
    p = os.path.join(root, rel)
    s = open(p, newline='').read()
    for old, new in pairs:
        if s.count(new) == 1:
            continue   # already applied
        assert s.count(old) == 1, (rel, old[:70], s.count(old))
        s = s.replace(old, new)
    open(p, 'w', newline='').write(s)

N = 'src/gallium/drivers/nouveau/'

edit(N + 'codegen/nv50_ir_emit_gm107.cpp', [
    ('void\nCodeEmitterGM107::emitIPA()\n',
     '/* LSWTCS (mesa_nvcache_edits.py): fixup functions <-> ids for stored programs */\n'
     '} // namespace nv50_ir\n'
     'extern "C" int\nlsw_nv_fixups_pack(void *data, bool pack)\n{\n'
     '   nv50_ir::FixupInfo *info = reinterpret_cast<nv50_ir::FixupInfo *>(data);\n'
     '   for (uint32_t i = 0; i < info->count; ++i) {\n'
     '      nv50_ir::FixupApply &fn = info->entry[i].apply;\n'
     '      if (pack) {\n'
     '         const uintptr_t id = fn == nv50_ir::interpApply ? 1 : fn == nv50_ir::selpFlip ? 2 : 0;\n'
     '         if (!id) return 0;\n'
     '         fn = reinterpret_cast<nv50_ir::FixupApply>(id);\n'
     '      } else {\n'
     '         const uintptr_t id = reinterpret_cast<uintptr_t>(fn);\n'
     '         if (id != 1 && id != 2) return 0;\n'
     '         fn = id == 1 ? nv50_ir::interpApply : nv50_ir::selpFlip;\n'
     '      }\n   }\n   return 1;\n}\n'
     'extern "C" unsigned\nlsw_nv_fixups_size(const void *data)\n{\n'
     '   return data ? sizeof(nv50_ir::FixupInfo) + static_cast<const nv50_ir::FixupInfo *>(data)->count * sizeof(nv50_ir::FixupEntry) : 0;\n}\n'
     'extern "C" unsigned\nlsw_nv_relocs_size(const void *data)\n{\n'
     '   return data ? sizeof(nv50_ir::RelocInfo) + static_cast<const nv50_ir::RelocInfo *>(data)->count * sizeof(nv50_ir::RelocEntry) : 0;\n}\n'
     'namespace nv50_ir {\n\n'
     'void\nCodeEmitterGM107::emitIPA()\n'),
])

HELPERS = r'''/* LSWTCS (mesa_nvcache_edits.py): finished programs kept by the application */
#include "util/mesa-sha1.h"
#define LSW_NVCACHE_VERSION 1
extern __attribute__((weak)) void *lsw_nvcache_get(const unsigned char key[20], unsigned *size); /* malloc'd, or NULL */
extern __attribute__((weak)) void lsw_nvcache_put(const unsigned char key[20], const void *blob, unsigned size, unsigned generate_us);
extern __attribute__((weak)) uint64_t lsw_nvcache_now_us(void);
extern int lsw_nv_fixups_pack(void *data, bool pack);
extern unsigned lsw_nv_fixups_size(const void *data);
extern unsigned lsw_nv_relocs_size(const void *data);
struct lsw_nv_blob { uint32_t version, info_size, code_size, reloc_size, fixup_size, pad; };

static void
lsw_nv_strip(struct nv50_ir_prog_info *i)
{
   i->bin.code = NULL; i->bin.source = NULL; i->bin.relocData = NULL; i->bin.fixupData = NULL; i->bin.syms = NULL;
   i->immd.buf = NULL; i->immd.data = NULL; i->immd.type = NULL;
   i->assignSlots = NULL; i->driverPriv = NULL;
}

static void *
lsw_nv_dup(const uint8_t *src, unsigned size)
{
   void *p = size ? MALLOC(size) : NULL;
   if (p) memcpy(p, src, size);
   return p;
}

static bool
lsw_nv_load(struct nv50_ir_prog_info *info, const unsigned char key[20])
{
   unsigned size = 0;
   uint8_t *blob = lsw_nvcache_get(key, &size);
   struct lsw_nv_blob h;
   bool ok = false;
   if (!blob) return false;
   if (size >= sizeof h) {
      memcpy(&h, blob, sizeof h);
      ok = h.version == LSW_NVCACHE_VERSION && h.info_size == sizeof(*info) && h.code_size &&
           (uint64_t)sizeof h + h.info_size + h.code_size + h.reloc_size + h.fixup_size == size;
   }
   if (ok) {
      const uint8_t *p = blob + sizeof h;
      struct nv50_ir_prog_info *n = MALLOC(sizeof *n);
      void *code = lsw_nv_dup(p + h.info_size, h.code_size);
      void *rel = lsw_nv_dup(p + h.info_size + h.code_size, h.reloc_size);
      void *fix = lsw_nv_dup(p + h.info_size + h.code_size + h.reloc_size, h.fixup_size);
      ok = n && code && (rel || !h.reloc_size) && (fix || !h.fixup_size);
      if (ok) {
         memcpy(n, p, sizeof *n);
         ok = n->bin.codeSize == h.code_size && n->type == info->type && n->target == info->target &&
              lsw_nv_relocs_size(rel) == h.reloc_size && lsw_nv_fixups_size(fix) == h.fixup_size &&
              (!fix || lsw_nv_fixups_pack(fix, false));
      }
      if (ok) {
         n->bin.source = info->bin.source; n->assignSlots = info->assignSlots; n->driverPriv = info->driverPriv;
         n->bin.code = code; n->bin.relocData = rel; n->bin.fixupData = fix;
         *info = *n;
      } else {
         FREE(code); FREE(rel); FREE(fix);
      }
      FREE(n);
   }
   free(blob);
   return ok;
}

static void
lsw_nv_store(const struct nv50_ir_prog_info *info, const unsigned char key[20], unsigned us)
{
   struct lsw_nv_blob h = { LSW_NVCACHE_VERSION, sizeof *info, info->bin.codeSize,
                            lsw_nv_relocs_size(info->bin.relocData), lsw_nv_fixups_size(info->bin.fixupData), 0 };
   const unsigned size = sizeof h + h.info_size + h.code_size + h.reloc_size + h.fixup_size;
   uint8_t *blob = CALLOC(1, size), *p = blob;
   if (!blob) return;
   memcpy(p, &h, sizeof h); p += sizeof h;
   memcpy(p, info, sizeof *info); lsw_nv_strip((struct nv50_ir_prog_info *)p); p += h.info_size;
   memcpy(p, info->bin.code, h.code_size); p += h.code_size;
   if (h.reloc_size) memcpy(p, info->bin.relocData, h.reloc_size);
   p += h.reloc_size;
   if (h.fixup_size) memcpy(p, info->bin.fixupData, h.fixup_size);
   if (!h.fixup_size || lsw_nv_fixups_pack(p, true))
      lsw_nvcache_put(key, blob, size, us);
   FREE(blob);
}

static int
lsw_nv_generate(struct nv50_ir_prog_info *info)
{
   unsigned char key[20];
   struct nv50_ir_prog_info in;
   struct mesa_sha1 ctx;
   const char *fmz = getenv("NV50_MUL_ZERO_WINS"); /* changes the code (mesa_fmz_edits.py) */
   const uint32_t ver[3] = { LSW_NVCACHE_VERSION, sizeof in, fmz && fmz[0] == '1' };
   uint64_t t0;
   int ret;
   if (!lsw_nvcache_get || !lsw_nvcache_put || !lsw_nvcache_now_us ||
       info->type == PIPE_SHADER_COMPUTE || info->bin.sourceRep != PIPE_SHADER_IR_TGSI)
      return nv50_ir_generate_code(info);
   memcpy(&in, info, sizeof in); /* info came from CALLOC: the padding is zero too */
   lsw_nv_strip(&in);
   _mesa_sha1_init(&ctx);
   _mesa_sha1_update(&ctx, ver, sizeof ver);
   _mesa_sha1_update(&ctx, &in, sizeof in);
   _mesa_sha1_update(&ctx, info->bin.source, tgsi_num_tokens(info->bin.source) * sizeof(struct tgsi_token));
   _mesa_sha1_final(&ctx, key);
   if (lsw_nv_load(info, key))
      return 0;
   t0 = lsw_nvcache_now_us();
   ret = nv50_ir_generate_code(info);
   if (!ret)
      lsw_nv_store(info, key, (unsigned)(lsw_nvcache_now_us() - t0));
   return ret;
}

bool
nvc0_program_translate(struct nvc0_program *prog, uint16_t chipset,
'''
edit(N + 'nvc0/nvc0_program.c', [
    ('bool\nnvc0_program_translate(struct nvc0_program *prog, uint16_t chipset,\n', HELPERS),
    ('   ret = nv50_ir_generate_code(info);\n   if (ret) {\n      NOUVEAU_ERR("shader translation',
     '   ret = lsw_nv_generate(info);\n   if (ret) {\n      NOUVEAU_ERR("shader translation'),
])
print('mesa_nvcache_edits: ok')
