/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "air_to_nir.h"
#include "air_test_fixture.h"
#include "air_cpu.h"
#include "compiler/nir/nir_serialize.h"
#include "util/blob.h"
#include "util/ralloc.h"

#include <inttypes.h>

#define CHECK(x) do { if (!(x)) { \
   fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); \
} } while (0)

static const nir_shader_compiler_options nir_options;

static bool
bind_ssbo(const struct stela_air_buffer *buffer, unsigned *slot, void *data)
{
   (void)data;
   CHECK(buffer->index == 7 && buffer->address_space == 1 &&
         buffer->access == STELA_AIR_READ_WRITE);
   *slot = 2;
   return true;
}

static nir_shader *
compute(LLVMMemoryBufferRef bc, const unsigned shape[3], const struct stela_air_constant_value *constant,
        stela_air_bind_texture texture, stela_air_bind_sampler sampler)
{
   const struct stela_air_options options = {
      .workgroup_size = {shape[0], shape[1], shape[2]},
      .max_instructions = 4096, .fp_profile = STELA_AIR_FP_METAL,
      .max_threadgroup_bytes = 256,
      .bind_ssbo = bind_ssbo, .ssbo_count = 3,
      .constants = constant, .constant_count = constant != NULL,
      .bind_texture = texture, .bind_sampler = sampler,
   };
   struct stela_air_error error;
   nir_shader *shader = stela_air_to_nir(LLVMGetBufferStart(bc), LLVMGetBufferSize(bc),
                                        "kernel", &nir_options, &options, &error);
   LLVMDisposeMemoryBuffer(bc);
   if (!shader)
      fprintf(stderr, "AIR translation %u at %u: %s\n", error.kind,
              error.instruction, error.detail);
   CHECK(shader && error.kind == STELA_AIR_OK && shader->info.num_ssbos == 3);
   return shader;
}

static void
equal_words(const char *name, const uint32_t *actual, const uint32_t *want, unsigned count)
{
   for (unsigned i = 0; i < count; i++) {
      if (actual[i] != want[i]) {
         fprintf(stderr, "%s word %u: expected %08" PRIx32 ", actual %08" PRIx32 "\n",
                 name, i, want[i], actual[i]);
         exit(1);
      }
   }
}

static void
run_words(const char *name, nir_shader *nir, struct air_cpu_io *io, const uint32_t *want,
          unsigned barriers)
{
   air_cpu_execute(nir, io);
   equal_words(name, io->ssbo, want, io->ssbo_words);
   CHECK(io->barriers == barriers);
   printf("PASS %s: %zu exact words, %u barriers\n", name, io->ssbo_words, io->barriers);
   if (io->ssbo_words <= 8) {
      fputs("  actual =", stdout);
      for (size_t i = 0; i < io->ssbo_words; i++)
         printf(" %08" PRIx32, io->ssbo[i]);
      putchar('\n');
   }
}

static void
arithmetic(void)
{
   const char *body =
      "%i = zext i32 %tid to i64\n"
      "%address = getelementptr <4 x i32>, ptr addrspace(1) %out, i64 %i\n"
      "%in = load <4 x i32>, ptr addrspace(1) %address, align 4\n"
      "%raw = extractelement <4 x i32> %in, i32 0\n"
      "%floats = bitcast <4 x i32> %in to <4 x float>\n"
      "%xy = shufflevector <4 x float> %floats, <4 x float> %floats, <2 x i32> <i32 1, i32 2>\n"
      "%mul = fmul <2 x float> %xy, <float 2.0, float -2.0>\n"
      "%sum = fadd <2 x float> %mul, <float 0.5, float -0.5>\n"
      "%halves = fptrunc <2 x float> %sum to <2 x half>\n"
      "%packed = bitcast <2 x half> %halves to i32\n"
      "%unpack = bitcast i32 %packed to <2 x half>\n"
      "%wide = fpext <2 x half> %unpack to <2 x float>\n"
      "%fbits = bitcast <2 x float> %wide to <2 x i32>\n"
      "%x = extractelement <2 x i32> %fbits, i32 0\n"
      "%y = extractelement <2 x i32> %fbits, i32 1\n"
      "%isneg = icmp slt i32 %raw, 0\n"
      "br i1 %isneg, label %neg, label %pos\n"
      "neg:\n%abs = sub i32 0, %raw\nbr label %done\n"
      "pos:\n%plus = add i32 %raw, 7\nbr label %done\n"
      "done:\n%integer = phi i32 [%abs, %neg], [%plus, %pos]\n"
      "%v0 = insertelement <4 x i32> zeroinitializer, i32 %integer, i32 0\n"
      "%v1 = insertelement <4 x i32> %v0, i32 %packed, i32 1\n"
      "%v2 = insertelement <4 x i32> %v1, i32 %x, i32 2\n"
      "%v3 = insertelement <4 x i32> %v2, i32 %y, i32 3\n"
      "store <4 x i32> %v3, ptr addrspace(1) %address, align 4\n"
      "ret void\n";
   /* Inputs (-5, 1.25, 2) and (8, -1.25, -0.5) produce (3, -4.5)
    * and (-2, 0.5), exactly representable in both IEEE 754 formats. */
   uint32_t words[] = {0xfffffffb, 0x3fa00000, 0x40000000, 0xcccccccc,
                       8, 0xbfa00000, 0xbf000000, 0xcccccccc};
   const uint32_t want[] = {5, 0xc4804200, 0x40400000, 0xc0900000,
                            15, 0x3800c000, 0xc0000000, 0x3f000000};
   nir_shader *nir = compute(stela_air_test_bitcode(body, ""), (unsigned[]){2, 1, 1},
                             NULL, NULL, NULL);
   struct air_cpu_io io = {.ssbo = words, .ssbo_words = ARRAY_SIZE(words),
                           .ssbo_slot = 2, .lanes = 2, .subgroup = 2};
   run_words("integer/float/half/vector/buffer/branch", nir, &io, want, 0);
   ralloc_free(nir);
}

static void
function_constants(void)
{
   const char *body =
      "%defined = call i1 @air.is_function_constant_defined(ptr addrspace(2) @shift)\n"
      "br i1 %defined, label %on, label %off\n"
      "on:\n"
      "%value = load i32, ptr addrspace(2) @shift, align 4\n"
      "%add = add i32 %value, 5\n"
      "store i32 %add, ptr addrspace(1) %out, align 4\n"
      "br label %off\n"
      "off:\nret void\n";
   const char *extra =
      "@shift = external addrspace(2) constant i32\n"
      "declare i1 @air.is_function_constant_defined(ptr addrspace(2))\n"
      "!air.function_constants = !{!50}\n"
      "!50 = !{ptr addrspace(2) @shift, !\"uint\", !\"shift\", i32 4, i1 false}\n";
   uint32_t shift = 19;
   const struct stela_air_constant_value value = {.index = 4, .bytes = &shift, .size = sizeof(shift)};
   for (unsigned supplied = 0; supplied < 2; supplied++) {
      uint32_t word = 0xdeadbeef;
      const uint32_t want = supplied ? 24 : 0xdeadbeef;
      nir_shader *nir = compute(stela_air_test_bitcode(body, extra), (unsigned[]){1, 1, 1},
                                supplied ? &value : NULL, NULL, NULL);
      struct air_cpu_io io = {.ssbo = &word, .ssbo_words = 1, .ssbo_slot = 2,
                              .lanes = 1, .subgroup = 1};
      run_words(supplied ? "function constant present" : "function constant absent",
                nir, &io, &want, 0);
      ralloc_free(nir);
   }
}

static void
invocation_ids(void)
{
   const char *prefix =
      "target datalayout = \"e-p:64:64-i64:64-n8:16:32\"\n"
      "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
      "define void @kernel(<3 x i32> %position, ptr addrspace(1) %out,"
      " <3 x i32> %group, i32 %index, <3 x i32> %counts) {\n";
   const char *body =
      "%gx = extractelement <3 x i32> %group, i32 0\n"
      "%gy = extractelement <3 x i32> %group, i32 1\n"
      "%gz = extractelement <3 x i32> %group, i32 2\n"
      "%plane = mul i32 %gz, 2\n"
      "%row = add i32 %plane, %gy\n"
      "%group_row = mul i32 %row, 4\n"
      "%group_id = add i32 %group_row, %gx\n"
      "%first = mul i32 %group_id, 24\n"
      "%invocation = add i32 %first, %index\n"
      "%offset = mul i32 %invocation, 12\n"
      "%record = getelementptr i32, ptr addrspace(1) %out, i32 %offset\n"
      "%index_slot = getelementptr i32, ptr addrspace(1) %record, i32 3\n"
      "%group_slot = getelementptr i32, ptr addrspace(1) %record, i32 4\n"
      "%counts_slot = getelementptr i32, ptr addrspace(1) %record, i32 8\n"
      "store <3 x i32> %position, ptr addrspace(1) %record, align 4\n"
      "store i32 %index, ptr addrspace(1) %index_slot, align 4\n"
      "store <3 x i32> %group, ptr addrspace(1) %group_slot, align 4\n"
      "store <3 x i32> %counts, ptr addrspace(1) %counts_slot, align 4\n"
      "ret void\n";
   const char *metadata_format =
      "}\n!air.version = !{!0}\n!air.language_version = !{!1}\n!air.kernel = !{!2}\n"
      "!0 = !{i32 2, i32 8, i32 0}\n!1 = !{!\"Metal\", i32 4, i32 0, i32 0}\n"
      "!2 = !{ptr @kernel, !3, !4}\n!3 = !{}\n!4 = !{!5, !6, !7, !8, !9}\n"
      "!5 = !{i32 0, !\"%s\", !\"air.arg_type_name\", !\"uint3\", !\"air.arg_name\", !\"position\"}\n"
      "!6 = !{i32 1, !\"air.buffer\", !\"air.location_index\", i32 7, i32 1, !\"air.read_write\","
      " !\"air.address_space\", i32 1, !\"air.arg_type_size\", i32 4, !\"air.arg_type_align_size\", i32 4,"
      " !\"air.arg_type_name\", !\"uint\", !\"air.arg_name\", !\"out\"}\n"
      "!7 = !{i32 2, !\"air.threadgroup_position_in_grid\", !\"air.arg_type_name\", !\"uint3\","
      " !\"air.arg_name\", !\"group\"}\n"
      "!8 = !{i32 3, !\"air.thread_index_in_threadgroup\", !\"air.arg_type_name\", !\"uint\","
      " !\"air.arg_name\", !\"index\"}\n"
      "!9 = !{i32 4, !\"air.threadgroups_per_grid\", !\"air.arg_type_name\", !\"uint3\","
      " !\"air.arg_name\", !\"counts\"}\n";
   /* Compile the two position arguments separately so a grid-to-local
    * substitution remains valid AIR and reaches the numerical comparison. */
   const char *const positions[] = {"air.thread_position_in_grid",
                                    "air.thread_position_in_threadgroup"};
   for (unsigned local = 0; local < ARRAY_SIZE(positions); local++) {
      char metadata[1024];
      int chars = snprintf(metadata, sizeof(metadata), metadata_format, positions[local]);
      CHECK(chars > 0 && (size_t)chars < sizeof(metadata));
      nir_shader *nir = compute(stela_air_test_custom_bitcode(prefix, body, metadata, ""),
                                (unsigned[]){2, 3, 4}, NULL, NULL, NULL);

      const uint32_t sentinel = 0xcacacaca;
      uint32_t words[4 * 2 * 3 * 24 * 12], want[ARRAY_SIZE(words)];
      for (unsigned i = 0; i < ARRAY_SIZE(words); i++)
         words[i] = sentinel;
      /* Enumerate the dispatch directly in coordinate order. Buffer rows
       * follow the groups, then the invocations within each group. */
      uint32_t *row = want;
      for (unsigned gz = 0; gz < 3; gz++)
         for (unsigned gy = 0; gy < 2; gy++)
            for (unsigned gx = 0; gx < 4; gx++) {
               unsigned index = 0;
               for (unsigned z = 0; z < 4; z++)
                  for (unsigned y = 0; y < 3; y++)
                     for (unsigned x = 0; x < 2; x++, index++, row += 12) {
                        row[0] = local ? x : 2 * gx + x;
                        row[1] = local ? y : 3 * gy + y;
                        row[2] = local ? z : 4 * gz + z;
                        row[3] = index;
                        row[4] = gx;
                        row[5] = gy;
                        row[6] = gz;
                        row[7] = sentinel;
                        row[8] = 4;
                        row[9] = 2;
                        row[10] = 3;
                        row[11] = sentinel;
                     }
            }
      CHECK(row == want + ARRAY_SIZE(want));
      struct air_cpu_io io = {
         .ssbo = words, .ssbo_words = ARRAY_SIZE(words), .ssbo_slot = 2,
         .lanes = 24, .subgroup = 8, .workgroups = {4, 2, 3},
      };
      run_words(local ? "local invocation position" : "global invocation position", nir, &io, want, 0);
      ralloc_free(nir);
   }
}

static void
workgroup(void)
{
   const char *body =
      "%local = and i32 %tid, 3\n"
      "%idx = zext i32 %local to i64\n"
      "%address = getelementptr [4 x i32], ptr addrspace(3) @shared, i64 0, i64 %idx\n"
      "%value = add i32 %tid, 11\n"
      "store i32 %value, ptr addrspace(3) %address, align 4\n"
      "call void @air.wg.barrier(i32 2, i32 5, i32 1) convergent\n"
      "%other = xor i64 %idx, 3\n"
      "%source = getelementptr [4 x i32], ptr addrspace(3) @shared, i64 0, i64 %other\n"
      "%read = load i32, ptr addrspace(3) %source, align 4\n"
      "%global = zext i32 %tid to i64\n"
      "%result = getelementptr i32, ptr addrspace(1) %out, i64 %global\n"
      "store i32 %read, ptr addrspace(1) %result, align 4\n"
      "ret void\n";
   const char *extra =
      "@shared = internal addrspace(3) global [4 x i32] undef, align 4\n"
      "declare void @air.wg.barrier(i32, i32, i32) convergent\n";
   uint32_t words[8] = {0};
   /* Each invocation reads the opposite end of its group's four words,
    * across the two modeled subgroups. The groups write different values. */
   const uint32_t want[] = {14, 13, 12, 11, 18, 17, 16, 15};
   struct air_cpu_io io = {.ssbo = words, .ssbo_words = ARRAY_SIZE(words),
                           .ssbo_slot = 2, .lanes = 4, .subgroup = 2, .workgroups = {2, 1, 1}};
   nir_shader *nir = compute(stela_air_test_bitcode(body, extra), (unsigned[]){4, 1, 1},
                             NULL, NULL, NULL);
   run_words("workgroup shared exchange", nir, &io, want, 2);
   ralloc_free(nir);
}

/* For the separately executed ACO fixture, bind the same shader body across
 * the Metal-style 64-bit buffer-address boundary. No address is ever supplied,
 * since the AIR-derived pipeline is compiled without dispatching it.
 */
static nir_def *
bind_global(nir_builder *b, const struct stela_air_buffer *buffer, void *data)
{
   (void)data;
   CHECK(buffer->index == 7 && buffer->address_space == 1);
   return nir_pack_64_2x32(b, nir_load_push_constant(b, 2, 32, nir_imm_int(b, 0), .range = 8));
}

static void
write_native_fixture(const char *path, LLVMMemoryBufferRef bc)
{
   const struct stela_air_options options = {
      .workgroup_size = {64, 1, 1}, .max_instructions = 4096, .bind_buffer = bind_global,
   };
   struct stela_air_error error;
   nir_shader *nir = stela_air_to_nir(LLVMGetBufferStart(bc), LLVMGetBufferSize(bc), "kernel",
                                     &nir_options, &options, &error);
   LLVMDisposeMemoryBuffer(bc);
   if (!nir)
      fprintf(stderr, "AIR native fixture: %s\n", error.detail);
   CHECK(nir && error.kind == STELA_AIR_OK);
   nir_validate_shader(nir, "AIR for hosted RADV");
   struct blob blob;
   blob_init(&blob);
   nir_serialize(&blob, nir, false);
   CHECK(!blob.out_of_memory && blob.size);
   FILE *file = fopen(path, "wb");
   CHECK(file && fwrite(blob.data, 1, blob.size, file) == blob.size && !fclose(file));
   blob_finish(&blob);
   ralloc_free(nir);
}

static void
subgroups(void)
{
   const char *prefix =
      "target datalayout = \"e-p:64:64-i64:64-n8:16:32\"\n"
      "target triple = \"air64_v28-apple-macosx26.7.0\"\n"
      "define void @kernel(i32 %tid, ptr addrspace(1) %out, i16 %lane) {\n";
   const char *metadata =
      "}\n!air.version = !{!0}\n!air.language_version = !{!1}\n!air.kernel = !{!2}\n"
      "!0 = !{i32 2, i32 8, i32 0}\n!1 = !{!\"Metal\", i32 4, i32 0, i32 0}\n"
      "!2 = !{ptr @kernel, !3, !4}\n!3 = !{}\n!4 = !{!5, !6, !7}\n"
      "!5 = !{i32 0, !\"air.thread_position_in_grid\", !\"air.arg_type_name\", !\"uint\","
      " !\"air.arg_name\", !\"tid\"}\n"
      "!6 = !{i32 1, !\"air.buffer\", !\"air.location_index\", i32 7, i32 1, !\"air.read_write\","
      " !\"air.address_space\", i32 1, !\"air.arg_type_size\", i32 4, !\"air.arg_type_align_size\", i32 4,"
      " !\"air.arg_type_name\", !\"uint\", !\"air.arg_name\", !\"out\"}\n"
      "!7 = !{i32 2, !\"air.thread_index_in_simdgroup\", !\"air.arg_type_name\", !\"ushort\","
      " !\"air.arg_name\", !\"lane\"}\n";
   const char *body =
      "%width = call i16 @air.get_simdgroup_size.i16()\n"
      "%wide = zext i16 %width to i32\n"
      "%mask = sub i32 %wide, 1\n"
      "%lane32 = zext i16 %lane to i32\n"
      "%partner = xor i32 %lane32, 1\n"
      "%idx = and i32 %partner, %mask\n"
      "%source = trunc i32 %idx to i16\n"
      "%sh = call i32 @air.simd_shuffle.u.i32(i32 %tid, i16 %source)\n"
      "%br = call i32 @air.simd_broadcast.u.i32(i32 %tid, i16 1)\n"
      "%first = icmp eq i32 %idx, 0\n"
      "%last = icmp eq i32 %idx, %mask\n"
      "%edge = or i1 %first, %last\n"
      "%vote = call i64 @air.simd_ballot.i64(i1 %edge)\n"
      "%sum = call i32 @air.simd_sum.u.i32(i32 %tid)\n"
      "%upper = lshr i64 %vote, 32\n"
      "%lo = trunc i64 %vote to i32\n"
      "%hi = trunc i64 %upper to i32\n"
      "%tid64 = zext i32 %tid to i64\n"
      "%a = insertelement <4 x i32> zeroinitializer, i32 %sh, i32 0\n"
      "%b = insertelement <4 x i32> %a, i32 %br, i32 1\n"
      "%c = insertelement <4 x i32> %b, i32 %lo, i32 2\n"
      "%d = insertelement <4 x i32> %c, i32 %hi, i32 3\n"
      "%p = getelementptr { <4 x i32>, i32, i32, i32 }, ptr addrspace(1) %out, i64 %tid64\n"
      "%q = getelementptr { <4 x i32>, i32, i32, i32 }, ptr addrspace(1) %p, i32 0, i32 1\n"
      "%r = getelementptr { <4 x i32>, i32, i32, i32 }, ptr addrspace(1) %p, i32 0, i32 2\n"
      "%id = getelementptr { <4 x i32>, i32, i32, i32 }, ptr addrspace(1) %p, i32 0, i32 3\n"
      "store i32 %lane32, ptr addrspace(1) %id, align 4\n"
      "store <4 x i32> %d, ptr addrspace(1) %p, align 4\n"
      "store i32 %sum, ptr addrspace(1) %q, align 4\n"
      "store i32 %wide, ptr addrspace(1) %r, align 4\n"
      "ret void\n";
   const char *extra =
      "declare i16 @air.get_simdgroup_size.i16()\n"
      "declare i32 @air.simd_shuffle.u.i32(i32, i16)\n"
      "declare i32 @air.simd_broadcast.u.i32(i32, i16)\n"
      "declare i64 @air.simd_ballot.i64(i1)\n"
      "declare i32 @air.simd_sum.u.i32(i32)\n";
   const char *native = getenv("STELA_AIR_QUAL_NIR");
   if (native)
      write_native_fixture(native, stela_air_test_custom_bitcode(prefix, body, metadata, extra));
   nir_shader *nir = compute(stela_air_test_custom_bitcode(prefix, body, metadata, extra),
                             (unsigned[]){64, 1, 1}, NULL, NULL, NULL);
   for (unsigned width = 32; width <= 64; width *= 2) {
      uint32_t words[64 * 8], want[64 * 8];
      for (unsigned lane = 0; lane < 64; lane++) {
         for (unsigned i = 0; i < 8; i++)
            words[8 * lane + i] = 0xcacacaca;
         unsigned base = lane >= width ? width : 0;
         want[8 * lane + 0] = lane ^ 1;
         want[8 * lane + 1] = base + 1;
         want[8 * lane + 2] = width == 64 ? 2 : UINT32_C(0x40000002);
         want[8 * lane + 3] = width == 64 ? UINT32_C(0x40000000) : 0;
         want[8 * lane + 4] = width == 64 ? 2016 : base ? 1520 : 496;
         want[8 * lane + 5] = width;
         want[8 * lane + 6] = lane - base;
         want[8 * lane + 7] = 0xcacacaca;
      }
      struct air_cpu_io io = {.ssbo = words, .ssbo_words = 64 * 8,
                              .ssbo_slot = 2, .lanes = 64, .subgroup = width};
      run_words(width == 32 ? "SIMD32 shuffle/broadcast/ballot/sum" :
                              "SIMD64 shuffle/broadcast/ballot/sum", nir, &io, want, 0);
      for (unsigned lane = 31; lane <= 32; lane++) {
         const uint32_t *row = &words[8 * lane];
         printf("  invocation %u: lane=%u width=%u shuffle=%u broadcast=%u ballot=%08" PRIx32
                "%08" PRIx32 " sum=%u\n", lane, row[6], row[5], row[0], row[1],
                row[3], row[2], row[4]);
      }
   }
   ralloc_free(nir);
}

static const char *shader_prefix =
   "target datalayout = \"e-p:64:64-i32:32-i64:64-f32:32-v128:128-n8:16:32\"\n"
   "target triple = \"air64_v29-apple-macosx27.2.0\"\n";

static const char *versions =
   "!air.version = !{!20}\n!air.language_version = !{!21}\n"
   "!20 = !{i32 2, i32 9, i32 0}\n!21 = !{!\"Metal\", i32 4, i32 1, i32 0}\n";

static nir_deref_instr *
bind_texture(nir_builder *b, const struct stela_air_texture *texture, const struct glsl_type *type,
             bool faces, nir_def *level, void *data)
{
   (void)data;
   CHECK(texture->index == 2 && !faces && !level);
   nir_variable *var = nir_variable_create(b->shader, nir_var_uniform, type, "test_texture");
   var->data.binding = 1;
   return nir_build_deref_var(b, var);
}

static nir_deref_instr *
bind_sampler(nir_builder *b, const struct stela_air_sampler *sampler, bool integer, void *data)
{
   (void)data;
   CHECK(sampler->index == 1 && !integer);
   nir_variable *var = nir_variable_create(b->shader, nir_var_uniform, glsl_bare_sampler_type(),
                                           "test_sampler");
   var->data.binding = 2;
   return nir_build_deref_var(b, var);
}

static void
texture(void)
{
   const char *body =
      "declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2),"
      " <2 x float>, i1, <2 x i32>, i1, float, float, i32)\n"
      "define void @kernel(i32 %tid, ptr addrspace(1) %tex, ptr addrspace(2) %sampler,"
      " ptr addrspace(1) %out) {\n"
      "%x = uitofp i32 %tid to float\n"
      "%step = fmul float %x, 0.5\n"
      "%u = fadd float %step, 0.25\n"
      "%uv = insertelement <2 x float> <float 0.0, float 0.75>, float %u, i32 0\n"
      "%s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex,"
      " ptr addrspace(2) %sampler, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer,"
      " i1 true, float 0.0, float 0.0, i32 0)\n"
      "%rgba = extractvalue { <4 x float>, i8 } %s, 0\n"
      "%idx = zext i32 %tid to i64\n"
      "%p = getelementptr <4 x float>, ptr addrspace(1) %out, i64 %idx\n"
      "store <4 x float> %rgba, ptr addrspace(1) %p, align 4\n"
      "ret void\n}\n";
   const char *metadata =
      "!air.kernel = !{!2}\n!2 = !{ptr @kernel, !3, !4}\n!3 = !{}\n!4 = !{!5, !6, !7, !8}\n"
      "!5 = !{i32 0, !\"air.thread_position_in_grid\", !\"air.arg_type_name\", !\"uint\","
      " !\"air.arg_name\", !\"tid\"}\n"
      "!6 = !{i32 1, !\"air.texture\", !\"air.location_index\", i32 2, i32 1, !\"air.sample\","
      " !\"air.arg_type_name\", !\"texture2d<float, sample>\", !\"air.arg_name\", !\"tex\"}\n"
      "!7 = !{i32 2, !\"air.sampler\", !\"air.location_index\", i32 1, i32 1,"
      " !\"air.arg_type_name\", !\"sampler\", !\"air.arg_name\", !\"sampler\"}\n"
      "!8 = !{i32 3, !\"air.buffer\", !\"air.location_index\", i32 7, i32 1, !\"air.read_write\","
      " !\"air.address_space\", i32 1, !\"air.arg_type_size\", i32 4, !\"air.arg_type_align_size\", i32 4,"
      " !\"air.arg_type_name\", !\"uint\", !\"air.arg_name\", !\"out\"}\n";
   static const float image[4][4] = {
      {0, 0, 0, 0}, {1, 1, 1, 1}, {1, 0.5, 0.25, 0}, {0.25, 1, 0, 0.5},
   };
   const uint32_t want[] = {0x3f800000, 0x3f000000, 0x3e800000, 0,
                            0x3e800000, 0x3f800000, 0, 0x3f000000};
   uint32_t words[8];
   for (unsigned i = 0; i < ARRAY_SIZE(words); i++)
      words[i] = 0xcacacaca;
   struct air_cpu_io io = {.ssbo = words, .ssbo_words = ARRAY_SIZE(words), .ssbo_slot = 2,
                           .lanes = 2, .subgroup = 2, .texels = image};
   nir_shader *nir = compute(stela_air_test_custom_bitcode(shader_prefix, body, metadata, versions),
                             (unsigned[]){2, 1, 1}, NULL, bind_texture, bind_sampler);
   run_words("texture explicit LOD, nearest", nir, &io, want, 0);
   ralloc_free(nir);
}

static nir_shader *
stage(LLVMMemoryBufferRef bc, const char *name, enum stela_air_stage stage)
{
   const struct stela_air_stage_options options = {
      .stage = stage, .resources = {.max_instructions = 256, .fp_profile = STELA_AIR_FP_METAL},
      .max_varying_slots = 16,
   };
   struct stela_air_error error;
   nir_shader *nir = stela_air_stage_to_nir(LLVMGetBufferStart(bc), LLVMGetBufferSize(bc),
                                            name, &nir_options, &options, &error);
   if (!nir)
      fprintf(stderr, "AIR stage %s: %s\n", name, error.detail);
   CHECK(nir && error.kind == STELA_AIR_OK);
   return nir;
}

static void
graphics(void)
{
   const char *body =
      "define <{ <4 x float> }> @vertex(i32 %id) {\n"
      "%x = uitofp i32 %id to float\n"
      "%scaled = fmul float %x, 0.25\n"
      "%position = insertelement <4 x float> <float 0.0, float -0.5, float 0.25, float 1.0>,"
      " float %scaled, i32 0\n"
      "%out = insertvalue <{ <4 x float> }> undef, <4 x float> %position, 0\n"
      "ret <{ <4 x float> }> %out\n}\n"
      "define <{ <4 x float> }> @fragment() {\n"
      "ret <{ <4 x float> }> <{ <4 x float> <float 0.125, float 0.25, float 0.5, float 1.0> }>\n}\n";
   const char *metadata =
      "!air.vertex = !{!1}\n!air.fragment = !{!6}\n"
      "!1 = !{ptr @vertex, !2, !3}\n!2 = !{!4}\n!3 = !{!5}\n"
      "!4 = !{!\"air.position\", !\"air.arg_type_name\", !\"float4\", !\"air.arg_name\", !\"position\"}\n"
      "!5 = !{i32 0, !\"air.vertex_id\", !\"air.arg_type_name\", !\"uint\", !\"air.arg_name\", !\"id\"}\n"
      "!6 = !{ptr @fragment, !7, !9}\n!7 = !{!8}\n"
      "!8 = !{!\"air.render_target\", i32 0, i32 0, !\"air.arg_type_name\", !\"float4\"}\n!9 = !{}\n";
   LLVMMemoryBufferRef bc = stela_air_test_custom_bitcode(shader_prefix, body, metadata, versions);
   nir_shader *vs = stage(bc, "vertex", STELA_AIR_VERTEX);
   nir_shader *fs = stage(bc, "fragment", STELA_AIR_FRAGMENT);
   LLVMDisposeMemoryBuffer(bc);
   struct air_cpu_io vertex = {.lanes = 1, .subgroup = 1, .vertex_id = 3,
                               .output_location = VARYING_SLOT_POS};
   struct air_cpu_io fragment = {.lanes = 1, .subgroup = 1, .output_location = FRAG_RESULT_DATA0};
   const uint32_t pos[] = {0x3f400000, 0xbf000000, 0x3e800000, 0x3f800000};
   const uint32_t rgba[] = {0x3e000000, 0x3e800000, 0x3f000000, 0x3f800000};
   air_cpu_execute(vs, &vertex);
   air_cpu_execute(fs, &fragment);
   CHECK(vertex.output_mask == 15 && fragment.output_mask == 15);
   equal_words("vertex position", vertex.output, pos, ARRAY_SIZE(pos));
   equal_words("fragment color", fragment.output, rgba, ARRAY_SIZE(rgba));
   puts("PASS vertex position and fragment color: four exact components each");
   for (unsigned i = 0; i < 4; i++)
      printf("  component %u: position=%08" PRIx32 " color=%08" PRIx32 "\n",
             i, vertex.output[i], fragment.output[i]);
   ralloc_free(vs);
   ralloc_free(fs);
}

int
main(void)
{
   glsl_type_singleton_init_or_ref();
   arithmetic();
   function_constants();
   invocation_ids();
   workgroup();
   subgroups();
   texture();
   graphics();
   glsl_type_singleton_decref();
   return 0;
}
