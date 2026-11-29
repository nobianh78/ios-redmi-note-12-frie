/*
 * DarwinFire: offline generator for Stage G2 Mali-G52 (Bifrost v7) CoreAnimation 2D/2.5D pipeline.
 * Built inside a Mesa 24.0.2 tree (src/panfrost/lib, PAN_ARCH=7) by .github/workflows/mali-gen.yml.
 *
 * Emits xnu/df_mali_g2_blob.h containing:
 *   - 4 compiled Bifrost v7 fragment shaders mapped at fixed GPU VA DF_MALI_G2_VA (0x10100000):
 *       0) FS_PRELOAD : texelFetch(tex0, xy, 0) -> preload existing destination surface into tile SRAM
 *       1) FS_SOLID   : premultiplied solid RGBA + optional branchless anti-aliased rounded-rect SDF
 *       2) FS_TEX     : bilinear/nearest textured quad with 2D affine UV matrix + tint/opacity + rrect SDF
 *       3) FS_BLUR    : 9-tap separable bilinear Gaussian blur (Control Center / Dock / Lockscreen glass)
 *   - 7 pre-packed RENDERER_STATE + BLEND descriptors:
 *       PRELOAD, SOLID_OPAQUE, SOLID_BLEND, TEX_OPAQUE, TEX_BLEND, BLUR_OPAQUE, BLUR_BLEND
 *   - 3 pre-packed SAMPLER descriptors: TXF (unnormalized nearest), LINEAR (normalized), NEAREST (normalized)
 *   - 1 pre-packed LOCAL_STORAGE descriptor (TLS)
 *   - Exact BIFROST_TILER_JOB template + field byte offsets + push-uniform word maps for each shader,
 *     validated offline via Mesa pandecode on both JS1 (TILER chain) and JS0 (FRAGMENT) jobs!
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <assert.h>
#include "compiler/nir/nir_builder.h"
#include "pan_shader.h"
#include "pan_format.h"
#include "pan_blend.h"
#include "pan_encoder.h"
#include "genxml/gen_macros.h"
#include "wrap.h"

#define G2_BLOB_VA   0x10100000ULL
#define G2_BLOB_MAX  0x4000

/* Fixed layout inside the 16 KB GPU-mapped G2 static blob */
#define G2_OFF_RSD_PRELOAD      0x0000  /* 64B RSD + 32B BLEND = 96B (pad to 128B) */
#define G2_OFF_RSD_SOLID_OPQ    0x0080
#define G2_OFF_RSD_SOLID_BLD    0x0100
#define G2_OFF_RSD_TEX_OPQ      0x0180
#define G2_OFF_RSD_TEX_BLD      0x0200
#define G2_OFF_RSD_BLUR_OPQ     0x0280
#define G2_OFF_RSD_BLUR_BLD     0x0300
#define G2_OFF_RSD_SOLID_ADD    0x0380  /* QuartzCore b12: additive Src + Dst */
#define G2_OFF_RSD_TEX_ADD      0x0400

#define G2_OFF_SAMP_TXF         0x0480  /* 32B SAMPLER: unnormalized nearest (preload) */
#define G2_OFF_SAMP_LINEAR      0x04A0  /* 32B SAMPLER: normalized bilinear clamp-to-edge */
#define G2_OFF_SAMP_NEAREST     0x04C0  /* 32B SAMPLER: normalized nearest clamp-to-edge */
#define G2_OFF_TLS              0x0500  /* 64B LOCAL_STORAGE */
#define G2_OFF_TILER_TMPL       0x0580  /* BIFROST_TILER_JOB template (256B -> ends 0x0680) */
#define G2_OFF_SHADERS          0x0800  /* Compiled Bifrost binaries, 128B aligned */

static uint8_t g2_blob[G2_BLOB_MAX];

static nir_def *
ubo_vec4(nir_builder *b, unsigned byte_off)
{
   return nir_load_ubo(b, 4, 32, nir_imm_int(b, 0), nir_imm_int(b, byte_off),
                       .align_mul = 16, .align_offset = 0,
                       .range_base = byte_off, .range = 16);
}

static nir_def *
emit_txf(nir_builder *b, unsigned idx, nir_def *coord)
{
   nir_tex_instr *tex = nir_tex_instr_create(b->shader, 2);
   tex->op = nir_texop_txf;
   tex->dest_type = nir_type_float32;
   tex->texture_index = idx;
   tex->sampler_index = 0;
   tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
   tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, coord);
   tex->coord_components = 2;
   tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(b, 0));
   nir_def_init(&tex->instr, &tex->def, 4, 32);
   nir_builder_instr_insert(b, &tex->instr);
   return &tex->def;
}

static nir_def *
emit_txl(nir_builder *b, unsigned idx, nir_def *uv)
{
   nir_tex_instr *tex = nir_tex_instr_create(b->shader, 2);
   tex->op = nir_texop_txl;
   tex->dest_type = nir_type_float32;
   tex->texture_index = idx;
   tex->sampler_index = 0;
   tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
   tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
   tex->coord_components = 2;
   tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_float(b, 0.0f));
   nir_def_init(&tex->instr, &tex->def, 4, 32);
   nir_builder_instr_insert(b, &tex->instr);
   return &tex->def;
}

/* Branchless anti-aliased rounded-rect SDF coverage in [0, 1].
 * p = gl_FragCoord.xy; rrect = (cx, cy, hx, hy); radius <= 0 -> 1.0. */
static nir_def *
emit_rrect_cov(nir_builder *b, nir_def *p, nir_def *rrect, nir_def *radius, nir_def *aa_inv)
{
   nir_def *center = nir_channels(b, rrect, 0x3);
   nir_def *half_sz = nir_channels(b, rrect, 0xc);
   nir_def *q = nir_fsub(b, nir_fabs(b, nir_fsub(b, p, center)), half_sz);
   nir_def *qpos = nir_fmax(b, q, nir_imm_vec2(b, 0.0f, 0.0f));
   nir_def *out_d = nir_fsqrt(b, nir_fdot2(b, qpos, qpos));
   nir_def *in_d = nir_fmin(b, nir_fmax(b, nir_channel(b, q, 0), nir_channel(b, q, 1)),
                            nir_imm_float(b, 0.0f));
   nir_def *sdf = nir_fsub(b, nir_fadd(b, out_d, in_d), radius);
   nir_def *cov = nir_fsat(b, nir_fsub(b, nir_imm_float(b, 0.5f), nir_fmul(b, sdf, aa_inv)));
   nir_def *has_r = nir_flt(b, nir_imm_float(b, 0.0f), radius);
   return nir_bcsel(b, has_r, cov, nir_imm_float(b, 1.0f));
}

struct compiled_fs {
   const char *name;
   unsigned off;
   unsigned size;
   struct pan_shader_info info;
};

static struct compiled_fs
compile_fs(nir_builder *b, unsigned *cursor, int uses_tex, int uses_ubo)
{
   struct panfrost_compile_inputs inputs = {
      .gpu_id = 0x7402,
      .no_idvs = true,
   };
   struct util_dynarray binary;
   struct compiled_fs res;
   memset(&res, 0, sizeof(res));
   res.name = b->shader->info.name;
   util_dynarray_init(&binary, NULL);

   nir_shader_gather_info(b->shader, nir_shader_get_entrypoint(b->shader));
   if (uses_tex) {
      BITSET_SET(b->shader->info.textures_used, 0);
      BITSET_SET(b->shader->info.samplers_used, 0);
   }
   if (uses_ubo) {
      b->shader->info.num_ubos = 1;
   }
   pan_shader_preprocess(b->shader, inputs.gpu_id);
   GENX(pan_shader_compile)(b->shader, &inputs, &binary, &res.info);

   *cursor = (*cursor + 127u) & ~127u;
   assert(*cursor + binary.size <= G2_BLOB_MAX);
   memcpy(g2_blob + *cursor, binary.data, binary.size);
   res.off = *cursor;
   res.size = binary.size;
   *cursor += binary.size;

   fprintf(stderr, "G2 shader %-12s @ 0x%04x (%3u B), regs=%u, push=%u:",
           res.name, res.off, res.size, res.info.work_reg_count, res.info.push.count);
   for (unsigned i = 0; i < res.info.push.count; i++) {
      fprintf(stderr, " u%u[%u]", res.info.push.words[i].ubo, res.info.push.words[i].offset);
   }
   fprintf(stderr, "\n");
   return res;
}

/* blend_mode: 0=OPAQUE (b1), 1=SRC_OVER premul (b3), 2=ADD Src+Dst (b12) */
static void
pack_rsd_pair(unsigned off, const struct compiled_fs *fs, int blend_mode)
{
   const struct pan_blendable_format rgba8 =
      GENX(panfrost_blendable_formats)[PIPE_FORMAT_R8G8B8A8_UNORM];

   pan_pack(g2_blob + off, RENDERER_STATE, cfg) {
      pan_shader_prepare_rsd(&fs->info, G2_BLOB_VA + fs->off, &cfg);
      cfg.multisample_misc.sample_mask = 0xFFFF;
      cfg.multisample_misc.depth_function = MALI_FUNC_ALWAYS;
      cfg.stencil_mask_misc.stencil_mask_front = 0xFF;
      cfg.stencil_mask_misc.stencil_mask_back = 0xFF;
      cfg.stencil_front.compare_function = MALI_FUNC_ALWAYS;
      cfg.stencil_front.stencil_fail = MALI_STENCIL_OP_REPLACE;
      cfg.stencil_front.depth_fail = MALI_STENCIL_OP_REPLACE;
      cfg.stencil_front.depth_pass = MALI_STENCIL_OP_REPLACE;
      cfg.stencil_front.mask = 0xFF;
      cfg.stencil_back = cfg.stencil_front;
      cfg.properties.zs_update_operation = MALI_PIXEL_KILL_STRONG_EARLY;
      if (blend_mode != 0) {
         cfg.properties.pixel_kill_operation = MALI_PIXEL_KILL_WEAK_EARLY;
         cfg.properties.allow_forward_pixel_to_kill = false;
         cfg.properties.allow_forward_pixel_to_be_killed = true;
      } else {
         cfg.properties.pixel_kill_operation = MALI_PIXEL_KILL_FORCE_EARLY;
         cfg.properties.allow_forward_pixel_to_kill = true;
      }
   }

   pan_pack(g2_blob + off + pan_size(RENDERER_STATE), BLEND, cfg) {
      cfg.round_to_fb_precision = true;
      if (blend_mode != 0) {
         enum pipe_blendfactor dst_f = (blend_mode == 2) ?
            PIPE_BLENDFACTOR_ONE : PIPE_BLENDFACTOR_INV_SRC_ALPHA;
         struct pan_blend_equation eq = {
            .blend_enable = true,
            .rgb_func = PIPE_BLEND_ADD,
            .rgb_src_factor = PIPE_BLENDFACTOR_ONE,
            .rgb_dst_factor = dst_f,
            .alpha_func = PIPE_BLEND_ADD,
            .alpha_src_factor = PIPE_BLENDFACTOR_ONE,
            .alpha_dst_factor = dst_f,
            .color_mask = 0xf,
         };
         cfg.load_destination = true;
         cfg.internal.mode = MALI_BLEND_MODE_FIXED_FUNCTION;
         pan_blend_to_fixed_function_equation(eq, &cfg.equation);
      } else {
         cfg.internal.mode = MALI_BLEND_MODE_OPAQUE;
         cfg.equation.rgb.a = MALI_BLEND_OPERAND_A_SRC;
         cfg.equation.rgb.b = MALI_BLEND_OPERAND_B_SRC;
         cfg.equation.rgb.c = MALI_BLEND_OPERAND_C_ZERO;
         cfg.equation.alpha.a = MALI_BLEND_OPERAND_A_SRC;
         cfg.equation.alpha.b = MALI_BLEND_OPERAND_B_SRC;
         cfg.equation.alpha.c = MALI_BLEND_OPERAND_C_ZERO;
         cfg.equation.color_mask = 0xf;
      }
      cfg.internal.fixed_function.num_comps = 4;
      cfg.internal.fixed_function.conversion.memory_format = rgba8.bifrost[0];
      cfg.internal.fixed_function.conversion.register_format = MALI_REGISTER_FILE_FORMAT_F32;
      cfg.internal.fixed_function.rt = 0;
   }
}

static void
emit_push_table(FILE *f, const char *sym, const struct compiled_fs *fs)
{
   fprintf(f, "#define DF_G2_PUSH_CNT_%s %u\n", sym, fs->info.push.count);
   fprintf(f, "static const uint16_t df_g2_push_off_%s[%u] = {",
           sym, fs->info.push.count ? fs->info.push.count : 1);
   if (fs->info.push.count == 0) {
      fprintf(f, "0");
   } else {
      for (unsigned i = 0; i < fs->info.push.count; i++) {
         fprintf(f, "%s%u", i ? ", " : "", fs->info.push.words[i].offset);
      }
   }
   fprintf(f, "};\n");
}

int
main(int argc, char **argv)
{
   const char *out_path = argc > 1 ? argv[1] : "xnu/df_mali_g2_blob.h";
   glsl_type_singleton_init_or_ref();
   unsigned cursor = G2_OFF_SHADERS;

   /* ---- Shader 0: FS_PRELOAD (preserve existing dst pixels in tile SRAM) ---- */
   struct compiled_fs fs_preload;
   {
      nir_builder b = nir_builder_init_simple_shader(
         MESA_SHADER_FRAGMENT, GENX(pan_shader_get_compiler_options)(), "g2_preload");
      nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "out0");
      out->data.location = FRAG_RESULT_DATA0;
      nir_def *xy = nir_f2i32(&b, nir_trim_vector(&b, nir_load_frag_coord(&b), 2));
      nir_store_var(&b, out, emit_txf(&b, 0, xy), 0xf);
      fs_preload = compile_fs(&b, &cursor, 1, 0);
   }

   /* ---- Shader 1: FS_SOLID (solid premultiplied RGBA + optional rrect SDF) ----
    * UBO0 (48 bytes):
    *   u0 (0..15)  = vec4(r, g, b, a)        premultiplied color
    *   u1 (16..31) = vec4(cx, cy, hx, hy)    rrect center + inner half-extents
    *   u2 (32..47) = vec4(radius, aa_inv, 0, 0)
    */
   struct compiled_fs fs_solid;
   {
      nir_builder b = nir_builder_init_simple_shader(
         MESA_SHADER_FRAGMENT, GENX(pan_shader_get_compiler_options)(), "g2_solid");
      nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "out0");
      out->data.location = FRAG_RESULT_DATA0;
      nir_def *u0 = ubo_vec4(&b, 0);
      nir_def *u1 = ubo_vec4(&b, 16);
      nir_def *u2 = ubo_vec4(&b, 32);
      nir_def *p = nir_trim_vector(&b, nir_load_frag_coord(&b), 2);
      nir_def *cov = emit_rrect_cov(&b, p, u1, nir_channel(&b, u2, 0), nir_channel(&b, u2, 1));
      nir_store_var(&b, out, nir_fmul(&b, u0, cov), 0xf);
      fs_solid = compile_fs(&b, &cursor, 0, 1);
   }

   /* ---- Shader 2: FS_TEX (textured quad + 2D affine UV + tint/opacity + rrect SDF) ----
    * UBO0 (64 bytes):
    *   u0 (0..15)  = vec4(m00, m01, tx, m10)
    *   u1 (16..31) = vec4(m11, ty, radius, aa_inv)
    *   u2 (32..47) = vec4(tr, tg, tb, ta)     tint/opacity multiplier
    *   u3 (48..63) = vec4(cx, cy, hx, hy)     rrect center + inner half-extents
    */
   struct compiled_fs fs_tex;
   {
      nir_builder b = nir_builder_init_simple_shader(
         MESA_SHADER_FRAGMENT, GENX(pan_shader_get_compiler_options)(), "g2_tex");
      nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "out0");
      out->data.location = FRAG_RESULT_DATA0;
      nir_def *u0 = ubo_vec4(&b, 0);
      nir_def *u1 = ubo_vec4(&b, 16);
      nir_def *u2 = ubo_vec4(&b, 32);
      nir_def *u3 = ubo_vec4(&b, 48);
      nir_def *p = nir_trim_vector(&b, nir_load_frag_coord(&b), 2);
      nir_def *px = nir_channel(&b, p, 0);
      nir_def *py = nir_channel(&b, p, 1);
      nir_def *u = nir_ffma(&b, px, nir_channel(&b, u0, 0),
                            nir_ffma(&b, py, nir_channel(&b, u0, 1), nir_channel(&b, u0, 2)));
      nir_def *v = nir_ffma(&b, px, nir_channel(&b, u0, 3),
                            nir_ffma(&b, py, nir_channel(&b, u1, 0), nir_channel(&b, u1, 1)));
      nir_def *c = nir_fmul(&b, emit_txl(&b, 0, nir_vec2(&b, u, v)), u2);
      nir_def *cov = emit_rrect_cov(&b, p, u3, nir_channel(&b, u1, 2), nir_channel(&b, u1, 3));
      nir_store_var(&b, out, nir_fmul(&b, c, cov), 0xf);
      fs_tex = compile_fs(&b, &cursor, 1, 1);
   }

   /* ---- Shader 3: FS_BLUR (9-tap separable bilinear Gaussian blur) ----
    * UBO0 (64 bytes):
    *   u0 (0..15)  = vec4(inv_w, inv_h, step_x, step_y)
    *   u1 (16..31) = vec4(w0, w1, o1, w2)
    *   u2 (32..47) = vec4(o2, w3, o3, w4)
    *   u3 (48..63) = vec4(o4, uv_off_x, uv_off_y, opacity)
    */
   struct compiled_fs fs_blur;
   {
      nir_builder b = nir_builder_init_simple_shader(
         MESA_SHADER_FRAGMENT, GENX(pan_shader_get_compiler_options)(), "g2_blur");
      nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "out0");
      out->data.location = FRAG_RESULT_DATA0;
      nir_def *u0 = ubo_vec4(&b, 0);
      nir_def *u1 = ubo_vec4(&b, 16);
      nir_def *u2 = ubo_vec4(&b, 32);
      nir_def *u3 = ubo_vec4(&b, 48);
      nir_def *p = nir_trim_vector(&b, nir_load_frag_coord(&b), 2);
      nir_def *inv_wh = nir_channels(&b, u0, 0x3);
      nir_def *step = nir_channels(&b, u0, 0xc);
      nir_def *uv = nir_ffma(&b, p, inv_wh, nir_channels(&b, u3, 0x6));

      nir_def *acc = nir_fmul(&b, emit_txl(&b, 0, uv), nir_channel(&b, u1, 0));
      nir_def *offs[4] = {
         nir_channel(&b, u1, 2), nir_channel(&b, u2, 0),
         nir_channel(&b, u2, 2), nir_channel(&b, u3, 0),
      };
      nir_def *wts[4] = {
         nir_channel(&b, u1, 1), nir_channel(&b, u1, 3),
         nir_channel(&b, u2, 1), nir_channel(&b, u2, 3),
      };
      for (int i = 0; i < 4; i++) {
         nir_def *d = nir_fmul(&b, step, offs[i]);
         nir_def *s = nir_fadd(&b, emit_txl(&b, 0, nir_fadd(&b, uv, d)),
                               emit_txl(&b, 0, nir_fsub(&b, uv, d)));
         acc = nir_ffma(&b, s, wts[i], acc);
      }
      nir_store_var(&b, out, nir_fmul(&b, acc, nir_channel(&b, u3, 3)), 0xf);
      fs_blur = compile_fs(&b, &cursor, 1, 1);
   }

   /* Pack 9 RENDERER_STATE + BLEND pairs */
   pack_rsd_pair(G2_OFF_RSD_PRELOAD,   &fs_preload, 0);
   pack_rsd_pair(G2_OFF_RSD_SOLID_OPQ, &fs_solid,   0);
   pack_rsd_pair(G2_OFF_RSD_SOLID_BLD, &fs_solid,   1);
   pack_rsd_pair(G2_OFF_RSD_TEX_OPQ,   &fs_tex,     0);
   pack_rsd_pair(G2_OFF_RSD_TEX_BLD,   &fs_tex,     1);
   pack_rsd_pair(G2_OFF_RSD_BLUR_OPQ,  &fs_blur,    0);
   pack_rsd_pair(G2_OFF_RSD_BLUR_BLD,  &fs_blur,    1);
   pack_rsd_pair(G2_OFF_RSD_SOLID_ADD, &fs_solid,   2);
   pack_rsd_pair(G2_OFF_RSD_TEX_ADD,   &fs_tex,     2);

   /* Pack 3 SAMPLER descriptors */
   pan_pack(g2_blob + G2_OFF_SAMP_TXF, SAMPLER, cfg) {
      cfg.normalized_coordinates = false;
      cfg.minify_nearest = true;
      cfg.magnify_nearest = true;
      cfg.wrap_mode_s = MALI_WRAP_MODE_CLAMP_TO_EDGE;
      cfg.wrap_mode_t = MALI_WRAP_MODE_CLAMP_TO_EDGE;
      cfg.wrap_mode_r = MALI_WRAP_MODE_CLAMP_TO_EDGE;
      cfg.clamp_integer_array_indices = false;
   }
   pan_pack(g2_blob + G2_OFF_SAMP_LINEAR, SAMPLER, cfg) {
      cfg.normalized_coordinates = true;
      cfg.minify_nearest = false;
      cfg.magnify_nearest = false;
      cfg.wrap_mode_s = MALI_WRAP_MODE_CLAMP_TO_EDGE;
      cfg.wrap_mode_t = MALI_WRAP_MODE_CLAMP_TO_EDGE;
      cfg.wrap_mode_r = MALI_WRAP_MODE_CLAMP_TO_EDGE;
      cfg.clamp_integer_array_indices = false;
   }
   pan_pack(g2_blob + G2_OFF_SAMP_NEAREST, SAMPLER, cfg) {
      cfg.normalized_coordinates = true;
      cfg.minify_nearest = true;
      cfg.magnify_nearest = true;
      cfg.wrap_mode_s = MALI_WRAP_MODE_CLAMP_TO_EDGE;
      cfg.wrap_mode_t = MALI_WRAP_MODE_CLAMP_TO_EDGE;
      cfg.wrap_mode_r = MALI_WRAP_MODE_CLAMP_TO_EDGE;
      cfg.clamp_integer_array_indices = false;
   }

   /* Pack empty LOCAL_STORAGE */
   pan_pack(g2_blob + G2_OFF_TLS, LOCAL_STORAGE, cfg) {
   }

   /* Pack a canonical 4-vertex TRIANGLE_STRIP TILER_JOB template + measure exact offsets */
   const unsigned tiler_job_sz = pan_size(TILER_JOB);
   const unsigned tiler_draw_off = pan_section_offset(TILER_JOB, DRAW);
   const unsigned tiler_tctx_off = pan_section_offset(TILER_JOB, TILER);
   const unsigned tiler_hdr_off  = pan_section_offset(TILER_JOB, HEADER);
   assert(G2_OFF_TILER_TMPL + tiler_job_sz <= G2_OFF_SHADERS);

   pan_section_pack(g2_blob + G2_OFF_TILER_TMPL, TILER_JOB, HEADER, cfg) {
      cfg.type = MALI_JOB_TYPE_TILER;
      cfg.index = 1;
   }
   panfrost_pack_work_groups_compute(
      pan_section_ptr(g2_blob + G2_OFF_TILER_TMPL, TILER_JOB, INVOCATION),
      1, 4, 1, 1, 1, 1, true, false);
   pan_section_pack(g2_blob + G2_OFF_TILER_TMPL, TILER_JOB, PRIMITIVE, cfg) {
      cfg.draw_mode = MALI_DRAW_MODE_TRIANGLE_STRIP;
      cfg.index_count = 4;
      cfg.job_task_split = 6;
   }
   pan_section_pack(g2_blob + G2_OFF_TILER_TMPL, TILER_JOB, PRIMITIVE_SIZE, cfg) {
      cfg.constant = 1.0f;
   }
   pan_section_pack(g2_blob + G2_OFF_TILER_TMPL, TILER_JOB, DRAW, cfg) {
      cfg.thread_storage = G2_BLOB_VA + G2_OFF_TLS;
      cfg.state = G2_BLOB_VA + G2_OFF_RSD_SOLID_BLD;
      cfg.four_components_per_vertex = true;
      cfg.front_face_ccw = true;
      cfg.cull_front_face = false;
      cfg.cull_back_face = false;
      cfg.clean_fragment_write = true;
   }

   const struct panfrost_format bgra = GENX(panfrost_pipe_format)[PIPE_FORMAT_B8G8R8A8_UNORM];
   fprintf(stderr, "G2 sizes: TILER_JOB=%u (hdr=%u draw=%u tiler=%u), DRAW=%u, TEX=%u, SURF=%u, VP=%u, UBO=%u, bgra.hw=0x%x\n",
           tiler_job_sz, tiler_hdr_off, tiler_draw_off, tiler_tctx_off,
           (unsigned)pan_size(DRAW), (unsigned)pan_size(TEXTURE),
           (unsigned)pan_size(SURFACE_WITH_STRIDE), (unsigned)pan_size(VIEWPORT),
           (unsigned)pan_size(UNIFORM_BUFFER), bgra.hw);

   /* ---- Self-check via Mesa pandecode: build a 2-quad TILER chain (solid + textured) + FRAGMENT job ---- */
   {
      const uint64_t WORK_VA = 0x41000000ULL, HEAP_VA = 0x51000000ULL, FB_VA = 0x7ce6a000ULL;
      const uint64_t TEX_PIX_VA = 0x100000000ULL;
      static uint8_t wm[0x4000] __attribute__((aligned(64)));
      static uint8_t hm[0x80000] __attribute__((aligned(4096)));
      memset(wm, 0, sizeof(wm));

      const unsigned W = 1080, H = 2400;
      const unsigned OFF_FJ   = 0x0000;
      const unsigned OFF_FBD  = 0x0100;
      const unsigned OFF_TCTX = 0x0300;
      const unsigned OFF_THP  = 0x0400;
      const unsigned OFF_SLOC = 0x0500;
      const unsigned OFF_PDCD = 0x0600;
      const unsigned OFF_PTEX = 0x0700;
      const unsigned OFF_PSRF = 0x0740;
      const unsigned OFF_PVP  = 0x0780;
      const unsigned OFF_PPOS = 0x07C0;
      const unsigned OFF_TJ0  = 0x1000;
      const unsigned OFF_TJ1  = 0x1200;
      const unsigned OFF_POS0 = 0x1400;
      const unsigned OFF_POS1 = 0x1440;
      const unsigned OFF_UBO0 = 0x1480;
      const unsigned OFF_UBO1 = 0x14C0;
      const unsigned OFF_UD0  = 0x1500;
      const unsigned OFF_UD1  = 0x1510;
      const unsigned OFF_PUSH0 = 0x1540;
      const unsigned OFF_PUSH1 = 0x1580;
      const unsigned OFF_QTEX = 0x1600;
      const unsigned OFF_QSRF = 0x1640;

      /* Tiler heap & polygon list (first 64KB of hm = polygon list, rest = heap chunks) */
      pan_pack(wm + OFF_THP, TILER_HEAP, cfg) {
         cfg.size = 0x40000;
         cfg.base = HEAP_VA + 0x10000;
         cfg.bottom = HEAP_VA + 0x10000;
         cfg.top = HEAP_VA + 0x50000;
      }
      pan_pack(wm + OFF_TCTX, TILER_CONTEXT, cfg) {
         cfg.hierarchy_mask = 0x28;
         cfg.fb_width = W;
         cfg.fb_height = H;
         cfg.heap = WORK_VA + OFF_THP;
         cfg.polygon_list = HEAP_VA;
         cfg.sample_pattern = MALI_SAMPLE_PATTERN_SINGLE_SAMPLED;
      }

      /* Preload DCD + tex0 (dst FB) + viewport */
      pan_pack(wm + OFF_PSRF, SURFACE_WITH_STRIDE, cfg) {
         cfg.pointer = FB_VA;
         cfg.row_stride = W * 4;
         cfg.surface_stride = W * H * 4;
      }
      pan_pack(wm + OFF_PTEX, TEXTURE, cfg) {
         cfg.dimension = MALI_TEXTURE_DIMENSION_2D;
         cfg.format = bgra.hw;
         cfg.width = W;
         cfg.height = H;
         cfg.swizzle = 0 | (1 << 3) | (2 << 6) | (3 << 9);
         cfg.texel_ordering = MALI_TEXTURE_LAYOUT_LINEAR;
         cfg.levels = 1;
         cfg.array_size = 1;
         cfg.sample_count = 1;
         cfg.surfaces = WORK_VA + OFF_PSRF;
      }
      pan_pack(wm + OFF_PVP, VIEWPORT, cfg) {
         cfg.minimum_x = 0.0f; cfg.minimum_y = 0.0f;
         cfg.maximum_x = W;    cfg.maximum_y = H;
         cfg.scissor_minimum_x = 0;     cfg.scissor_minimum_y = 0;
         cfg.scissor_maximum_x = W - 1; cfg.scissor_maximum_y = H - 1;
      }
      float ppos[16] = {0, 0, 0, 1, W, 0, 0, 1, 0, H, 0, 1, W, H, 0, 1};
      memcpy(wm + OFF_PPOS, ppos, sizeof(ppos));
      pan_pack(wm + OFF_PDCD, DRAW, cfg) {
         cfg.thread_storage = G2_BLOB_VA + G2_OFF_TLS;
         cfg.state = G2_BLOB_VA + G2_OFF_RSD_PRELOAD;
         cfg.position = WORK_VA + OFF_PPOS;
         cfg.viewport = WORK_VA + OFF_PVP;
         cfg.textures = WORK_VA + OFF_PTEX;
         cfg.samplers = G2_BLOB_VA + G2_OFF_SAMP_TXF;
         cfg.clean_fragment_write = false;
      }

      /* Quad 0: solid rounded rect */
      float q0_pos[16] = {100, 100, 0, 1, 300, 100, 0, 1, 100, 300, 0, 1, 300, 300, 0, 1};
      float q0_ubo[16] = {0.2f, 0.5f, 0.9f, 0.8f, 200, 200, 80, 80, 20, 1.0f, 0, 0, 0, 0, 0, 0};
      memcpy(wm + OFF_POS0, q0_pos, sizeof(q0_pos));
      memcpy(wm + OFF_UBO0, q0_ubo, sizeof(q0_ubo));
      pan_pack(wm + OFF_UD0, UNIFORM_BUFFER, cfg) {
         cfg.entries = 4;
         cfg.pointer = WORK_VA + OFF_UBO0;
      }
      for (unsigned i = 0; i < fs_solid.info.push.count; i++)
         memcpy(wm + OFF_PUSH0 + i * 4, wm + OFF_UBO0 + fs_solid.info.push.words[i].offset, 4);

      memcpy(wm + OFF_TJ0, g2_blob + G2_OFF_TILER_TMPL, tiler_job_sz);
      pan_section_pack(wm + OFF_TJ0, TILER_JOB, HEADER, cfg) {
         cfg.type = MALI_JOB_TYPE_TILER;
         cfg.index = 1;
         cfg.next = WORK_VA + OFF_TJ1;
      }
      pan_section_pack(wm + OFF_TJ0, TILER_JOB, DRAW, cfg) {
         cfg.thread_storage = G2_BLOB_VA + G2_OFF_TLS;
         cfg.state = G2_BLOB_VA + G2_OFF_RSD_SOLID_BLD;
         cfg.position = WORK_VA + OFF_POS0;
         cfg.viewport = WORK_VA + OFF_PVP;
         cfg.uniform_buffers = WORK_VA + OFF_UD0;
         cfg.push_uniforms = WORK_VA + OFF_PUSH0;
         cfg.four_components_per_vertex = true;
         cfg.front_face_ccw = true;
         cfg.clean_fragment_write = true;
      }
      pan_section_pack(wm + OFF_TJ0, TILER_JOB, TILER, cfg) {
         cfg.address = WORK_VA + OFF_TCTX;
      }

      /* Quad 1: textured bilinear rounded rect */
      float q1_pos[16] = {150, 150, 0, 1, 350, 150, 0, 1, 150, 350, 0, 1, 350, 350, 0, 1};
      float q1_ubo[16] = {1.0f/200, 0, -150.0f/200, 0, 1.0f/200, -150.0f/200, 24, 1.0f, 1, 1, 1, 1, 250, 250, 76, 76};
      memcpy(wm + OFF_POS1, q1_pos, sizeof(q1_pos));
      memcpy(wm + OFF_UBO1, q1_ubo, sizeof(q1_ubo));
      pan_pack(wm + OFF_UD1, UNIFORM_BUFFER, cfg) {
         cfg.entries = 4;
         cfg.pointer = WORK_VA + OFF_UBO1;
      }
      for (unsigned i = 0; i < fs_tex.info.push.count; i++)
         memcpy(wm + OFF_PUSH1 + i * 4, wm + OFF_UBO1 + fs_tex.info.push.words[i].offset, 4);
      pan_pack(wm + OFF_QSRF, SURFACE_WITH_STRIDE, cfg) {
         cfg.pointer = TEX_PIX_VA;
         cfg.row_stride = 256 * 4;
         cfg.surface_stride = 256 * 256 * 4;
      }
      pan_pack(wm + OFF_QTEX, TEXTURE, cfg) {
         cfg.dimension = MALI_TEXTURE_DIMENSION_2D;
         cfg.format = bgra.hw;
         cfg.width = 256;
         cfg.height = 256;
         cfg.swizzle = 0 | (1 << 3) | (2 << 6) | (3 << 9);
         cfg.texel_ordering = MALI_TEXTURE_LAYOUT_LINEAR;
         cfg.levels = 1;
         cfg.array_size = 1;
         cfg.sample_count = 1;
         cfg.surfaces = WORK_VA + OFF_QSRF;
      }

      memcpy(wm + OFF_TJ1, g2_blob + G2_OFF_TILER_TMPL, tiler_job_sz);
      pan_section_pack(wm + OFF_TJ1, TILER_JOB, HEADER, cfg) {
         cfg.type = MALI_JOB_TYPE_TILER;
         cfg.index = 2;
         cfg.next = 0;
      }
      pan_section_pack(wm + OFF_TJ1, TILER_JOB, DRAW, cfg) {
         cfg.thread_storage = G2_BLOB_VA + G2_OFF_TLS;
         cfg.state = G2_BLOB_VA + G2_OFF_RSD_TEX_BLD;
         cfg.position = WORK_VA + OFF_POS1;
         cfg.viewport = WORK_VA + OFF_PVP;
         cfg.textures = WORK_VA + OFF_QTEX;
         cfg.samplers = G2_BLOB_VA + G2_OFF_SAMP_LINEAR;
         cfg.uniform_buffers = WORK_VA + OFF_UD1;
         cfg.push_uniforms = WORK_VA + OFF_PUSH1;
         cfg.four_components_per_vertex = true;
         cfg.front_face_ccw = true;
         cfg.clean_fragment_write = true;
      }
      pan_section_pack(wm + OFF_TJ1, TILER_JOB, TILER, cfg) {
         cfg.address = WORK_VA + OFF_TCTX;
      }

      /* Fragment job + MFBD */
      uint16_t *sloc = (uint16_t *)(wm + OFF_SLOC);
      for (int i = 0; i < 64; i++) sloc[i] = 128;
      uint32_t *fbd = (uint32_t *)(wm + OFF_FBD);
      uint32_t *rt = fbd + 32;
      fbd[0] = 1; /* Pre Frame 0 = Always (preload dst) */
      fbd[4] = (uint32_t)(WORK_VA + OFF_SLOC); fbd[5] = (uint32_t)((WORK_VA + OFF_SLOC) >> 32);
      fbd[6] = (uint32_t)(WORK_VA + OFF_PDCD); fbd[7] = (uint32_t)((WORK_VA + OFF_PDCD) >> 32);
      fbd[8] = (W - 1) | ((H - 1) << 16);
      fbd[10] = (W - 1) | ((H - 1) << 16);
      fbd[11] = (8u << 9) | (1u << 24);
      fbd[12] = (1u << 29);
      fbd[14] = (uint32_t)(WORK_VA + OFF_TCTX); fbd[15] = (uint32_t)((WORK_VA + OFF_TCTX) >> 32);
      rt[0] = (1u << 26);
      rt[1] = 1u | (19u << 3) | (2u << 8) | ((2u | (1u << 3) | (0u << 6) | (3u << 9)) << 16) | (1u << 31);
      rt[8] = (uint32_t)FB_VA; rt[9] = 0;
      rt[10] = W * 4;
      rt[11] = W * H * 4;
      uint32_t *fj = (uint32_t *)(wm + OFF_FJ);
      fj[4] = 1u | (9u << 1) | (1u << 16);
      fj[9] = ((W - 1) >> 4) | (((H - 1) >> 4) << 16);
      uint64_t fbptr = (WORK_VA + OFF_FBD) | 1u;
      fj[10] = (uint32_t)fbptr; fj[11] = (uint32_t)(fbptr >> 32);

      struct pandecode_context *ctx = pandecode_create_context(true);
      pandecode_inject_mmap(ctx, G2_BLOB_VA, g2_blob, G2_BLOB_MAX, "g2_blob");
      pandecode_inject_mmap(ctx, WORK_VA, wm, sizeof(wm), "g2_work");
      pandecode_inject_mmap(ctx, HEAP_VA, hm, sizeof(hm), "g2_heap");
      fprintf(stderr, "=== pandecode of G2 JS1 TILER chain (2 quads) ===\n");
      pandecode_jc(ctx, WORK_VA + OFF_TJ0, 0x7402);
      fprintf(stderr, "=== pandecode of G2 JS0 FRAGMENT job ===\n");
      pandecode_jc(ctx, WORK_VA + OFF_FJ, 0x7402);
      pandecode_destroy_context(ctx);
   }

   /* Emit xnu/df_mali_g2_blob.h */
   FILE *f = fopen(out_path, "w");
   if (!f) { perror(out_path); return 1; }
   fprintf(f, "/* Generated by tools/mali_gen/df_mali_g2_gen.c (Mesa panfrost v7) - do not edit */\n");
   fprintf(f, "#define DF_MALI_G2_VA            0x%llxULL\n", (unsigned long long)G2_BLOB_VA);
   fprintf(f, "#define DF_MALI_G2_BLOB_SIZE     %u\n", cursor);
   fprintf(f, "#define DF_G2_RSD_PRELOAD        (DF_MALI_G2_VA + 0x%04x)\n", G2_OFF_RSD_PRELOAD);
   fprintf(f, "#define DF_G2_RSD_SOLID_OPQ      (DF_MALI_G2_VA + 0x%04x)\n", G2_OFF_RSD_SOLID_OPQ);
   fprintf(f, "#define DF_G2_RSD_SOLID_BLD      (DF_MALI_G2_VA + 0x%04x)\n", G2_OFF_RSD_SOLID_BLD);
   fprintf(f, "#define DF_G2_RSD_TEX_OPQ        (DF_MALI_G2_VA + 0x%04x)\n", G2_OFF_RSD_TEX_OPQ);
   fprintf(f, "#define DF_G2_RSD_TEX_BLD        (DF_MALI_G2_VA + 0x%04x)\n", G2_OFF_RSD_TEX_BLD);
   fprintf(f, "#define DF_G2_RSD_BLUR_OPQ       (DF_MALI_G2_VA + 0x%04x)\n", G2_OFF_RSD_BLUR_OPQ);
   fprintf(f, "#define DF_G2_RSD_BLUR_BLD       (DF_MALI_G2_VA + 0x%04x)\n", G2_OFF_RSD_BLUR_BLD);
   fprintf(f, "#define DF_G2_RSD_SOLID_ADD      (DF_MALI_G2_VA + 0x%04x)\n", G2_OFF_RSD_SOLID_ADD);
   fprintf(f, "#define DF_G2_RSD_TEX_ADD        (DF_MALI_G2_VA + 0x%04x)\n", G2_OFF_RSD_TEX_ADD);
   fprintf(f, "#define DF_G2_SAMP_TXF           (DF_MALI_G2_VA + 0x%04x)\n", G2_OFF_SAMP_TXF);
   fprintf(f, "#define DF_G2_SAMP_LINEAR        (DF_MALI_G2_VA + 0x%04x)\n", G2_OFF_SAMP_LINEAR);
   fprintf(f, "#define DF_G2_SAMP_NEAREST       (DF_MALI_G2_VA + 0x%04x)\n", G2_OFF_SAMP_NEAREST);
   fprintf(f, "#define DF_G2_TLS                (DF_MALI_G2_VA + 0x%04x)\n", G2_OFF_TLS);
   fprintf(f, "#define DF_G2_OFF_TILER_TMPL     0x%04x\n", G2_OFF_TILER_TMPL);
   fprintf(f, "#define DF_G2_TILER_JOB_SIZE     %u\n", tiler_job_sz);
   fprintf(f, "#define DF_G2_TILER_DRAW_OFF     %u\n", tiler_draw_off);
   fprintf(f, "#define DF_G2_TILER_TCTX_OFF     %u\n", tiler_tctx_off);
   fprintf(f, "#define DF_G2_BGRA_FMT_HW        0x%08xU\n", bgra.hw);
   /* Measure exact byte offsets of pointer fields inside DRAW & emit UBO / TEXTURE templates */
   {
      uint8_t d0[128], d1[128];
      struct { const char *name; int which; } probes[] = {
         {"DF_G2_DRAW_OFF_POS",  0}, {"DF_G2_DRAW_OFF_UBO",  1},
         {"DF_G2_DRAW_OFF_TEX",  2}, {"DF_G2_DRAW_OFF_SAMP", 3},
         {"DF_G2_DRAW_OFF_PUSH", 4}, {"DF_G2_DRAW_OFF_RSD",  5},
         {"DF_G2_DRAW_OFF_VP",   6}, {"DF_G2_DRAW_OFF_TLS",  7},
      };
      for (unsigned p = 0; p < 8; p++) {
         memset(d0, 0, sizeof(d0)); memset(d1, 0, sizeof(d1));
         pan_pack(d0, DRAW, cfg) { cfg.clean_fragment_write = true; }
         pan_pack(d1, DRAW, cfg) {
            cfg.clean_fragment_write = true;
            uint64_t k = 0x1122334455667700ULL;
            if (p == 0) cfg.position = k;
            if (p == 1) cfg.uniform_buffers = k;
            if (p == 2) cfg.textures = k;
            if (p == 3) cfg.samplers = k;
            if (p == 4) cfg.push_uniforms = k;
            if (p == 5) cfg.state = k;
            if (p == 6) cfg.viewport = k;
            if (p == 7) cfg.thread_storage = k;
         }
         unsigned found = 999;
         for (unsigned b = 0; b + 8 <= pan_size(DRAW); b += 8) {
            if (memcmp(d0 + b, d1 + b, 8) != 0) { found = b; break; }
         }
         assert(found < 128);
         fprintf(f, "#define %-24s %u\n", probes[p].name, found);
      }
      /* Emit exact Bifrost v7 UNIFORM_BUFFER encoding (entries=4, pointer=0 vs 0x10000) */
      uint8_t ub0[8] = {0}, ub1[8] = {0};
      pan_pack(ub0, UNIFORM_BUFFER, cfg) { cfg.entries = 4; cfg.pointer = 0; }
      pan_pack(ub1, UNIFORM_BUFFER, cfg) { cfg.entries = 4; cfg.pointer = 0x10000ULL; }
      uint64_t u0 = 0, u1 = 0;
      memcpy(&u0, ub0, 8);
      memcpy(&u1, ub1, 8);
      uint64_t diff = u1 ^ u0;
      int ptr_lshift = 0;
      if (diff >= 0x10000ULL) {
         while ((0x10000ULL << ptr_lshift) < diff && ptr_lshift < 32) ptr_lshift++;
      } else if (diff > 0) {
         while ((0x10000ULL >> (-ptr_lshift)) > diff && ptr_lshift > -32) ptr_lshift--;
      }
      fprintf(stderr, "G2 UNIFORM_BUFFER: entries4_base=0x%016llx u1=0x%016llx diff=0x%016llx lshift=%d\n",
              (unsigned long long)u0, (unsigned long long)u1, (unsigned long long)diff, ptr_lshift);
      fprintf(f, "#define DF_G2_UBO_ENTRIES4_BASE  0x%016llxULL\n", (unsigned long long)u0);
      fprintf(f, "#define DF_G2_UBO_PTR_LSHIFT     %d\n", ptr_lshift);

      /* Emit 4 exact 32B TEXTURE templates: [0]=BGRA8888 (f1), [1]=BGRX8888 (f3), [2]=A8->AAAA (f9), [3]=L8->LLL1 (f10) */
      const struct panfrost_format r8 = GENX(panfrost_pipe_format)[PIPE_FORMAT_R8_UNORM];
      struct { uint32_t fmt_hw; uint32_t swz; } fmts[4] = {
         { bgra.hw, (0u) | (1u << 3) | (2u << 6) | (3u << 9) }, /* BGRA -> RGBA */
         { bgra.hw, (0u) | (1u << 3) | (2u << 6) | (5u << 9) }, /* BGRX -> RGB1 */
         { r8.hw,   (0u) | (0u << 3) | (0u << 6) | (0u << 9) }, /* A8   -> RRRR */
         { r8.hw,   (0u) | (0u << 3) | (0u << 6) | (5u << 9) }, /* L8   -> RRR1 */
      };
      fprintf(f, "static const uint32_t df_g2_tex_tmpls[4][8] = {\n");
      for (int fi = 0; fi < 4; fi++) {
         uint8_t t_tmpl[32];
         memset(t_tmpl, 0, sizeof(t_tmpl));
         pan_pack(t_tmpl, TEXTURE, cfg) {
            cfg.dimension = MALI_TEXTURE_DIMENSION_2D;
            cfg.format = fmts[fi].fmt_hw;
            cfg.width = 1;
            cfg.height = 1;
            cfg.swizzle = fmts[fi].swz;
            cfg.texel_ordering = MALI_TEXTURE_LAYOUT_LINEAR;
            cfg.levels = 1;
            cfg.array_size = 1;
            cfg.sample_count = 1;
         }
         fprintf(f, "  {");
         for (unsigned i = 0; i < 8; i++) {
            uint32_t w; memcpy(&w, t_tmpl + i * 4, 4);
            fprintf(f, "%s0x%08xU", i ? ", " : "", w);
         }
         fprintf(f, "},\n");
      }
      fprintf(f, "};\n");
      fprintf(f, "#define df_g2_tex_tmpl (df_g2_tex_tmpls[0])\n");
      /* Also emit exact TILER_CONTEXT template (hierarchy_mask=0x28, single-sampled) */
      uint8_t tc_tmpl[128];
      memset(tc_tmpl, 0, sizeof(tc_tmpl));
      pan_pack(tc_tmpl, TILER_CONTEXT, cfg) {
         cfg.hierarchy_mask = 0x28;
         cfg.fb_width = 1080;
         cfg.fb_height = 2400;
         cfg.sample_pattern = MALI_SAMPLE_PATTERN_SINGLE_SAMPLED;
      }
      fprintf(f, "static const uint32_t df_g2_tctx_tmpl[16] = {");
      for (unsigned i = 0; i < 16; i++) {
         uint32_t w; memcpy(&w, tc_tmpl + i * 4, 4);
         fprintf(f, "%s0x%08xU", i ? ", " : "", w);
      }
      fprintf(f, "};\n");
   }
   emit_push_table(f, "PRELOAD", &fs_preload);
   emit_push_table(f, "SOLID",   &fs_solid);
   emit_push_table(f, "TEX",     &fs_tex);
   emit_push_table(f, "BLUR",    &fs_blur);
   fprintf(f, "static const uint8_t df_mali_g2_blob[%u] __attribute__((aligned(128))) = {", cursor);
   for (unsigned i = 0; i < cursor; i++) {
      fprintf(f, "%s0x%02x,", (i % 16) ? "" : "\n  ", g2_blob[i]);
   }
   fprintf(f, "\n};\n");
   fclose(f);
   fprintf(stderr, "wrote %s (%u bytes)\n", out_path, cursor);
   return 0;
}
