/* SPDX-License-Identifier: GPL-2.0-or-later */
/* RADV on amdgpu with no GPU: the image's route to a device, run on the host.
 * The program links RADV's objects as Mesa links its driver, Stela's libdrm
 * stand-in (compat/mesa/drm.c) in place of libdrm, libdrm_amdgpu from its
 * unchanged sources, and Stela's NIR options hook
 * (compat/mesa/radv_nir_options.c), and runs over Mesa's amdgpu no-op DRM
 * shim preloaded, which shows the device AMDGPU_GPU_ID names. It creates the
 * instance and the device of the one GPU the shim shows, checks what Vulkan
 * reports of it, asks the hook for each stage's NIR options, builds a compute
 * pipeline (ACO compiles it; its statistics count the instructions and code
 * bytes), and records, submits and waits for one dispatch, which the shim
 * accepts without running it. It then builds a second compute pipeline from
 * NIR made with the hook's options and given in
 * VkPipelineShaderStageNirCreateInfoMESA, as the Metal device gives every
 * shader, and checks that ACO compiled it and that RADV left the caller's NIR
 * as it was.
 *
 * The program is linked with --wrap=ioctl, so every ioctl of the linked code
 * passes through here and each amdgpu ioctl is counted.
 *
 * Usage: radv_device integrated|discrete|phoenix2 [context|allocation|gpu-va|rejected|unavailable]
 * Prints "RADV on amdgpu: ..." and "amdgpu ioctls: NAME=count ..." and exits
 * 0, or names the failed check. */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <vulkan/vulkan.h>

#include <stela/host.h>

#include "drm-uapi/amdgpu_drm.h"
#include "drm-uapi/drm.h"
#include "amd/common/amd_family.h"
#include "nir_builder.h"
#include "nir_serialize.h"
#include "util/blob.h"
#include "radv_physical_device.h"
#include "radv_device_shader.h"
#include "phoenix2_execute.h"
#include "vk_internal_exts.h"

#define CHECK(condition)                                                                       \
	do {                                                                                   \
		if (!(condition)) {                                                            \
			fprintf(stderr, "radv_device: %s:%d: %s\n", __FILE__, __LINE__, #condition); \
			exit(1);                                                               \
		}                                                                              \
	} while (0)
#define VK(call) CHECK((call) == VK_SUCCESS)

/* Mesa's shader stages up to compute, past whose count of every stage the
 * hook answers none. */
#define STAGES (MESA_SHADER_COMPUTE + 1)

/* RADV's loader entry under Mesa's name: the host build holds one driver,
 * where the image compiles it as radv_icdGetInstanceProcAddr. */
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance, const char *);
const void *stela_radv_nir_options(VkPhysicalDevice physical, unsigned stage);

/* amdgpu's ioctls by number, with how often the linked code made each. */
static const char *const names[] = {
	[DRM_AMDGPU_GEM_CREATE] = "GEM_CREATE",
	[DRM_AMDGPU_GEM_MMAP] = "GEM_MMAP",
	[DRM_AMDGPU_CTX] = "CTX",
	[DRM_AMDGPU_BO_LIST] = "BO_LIST",
	[DRM_AMDGPU_CS] = "CS",
	[DRM_AMDGPU_INFO] = "INFO",
	[DRM_AMDGPU_GEM_METADATA] = "GEM_METADATA",
	[DRM_AMDGPU_GEM_WAIT_IDLE] = "GEM_WAIT_IDLE",
	[DRM_AMDGPU_GEM_VA] = "GEM_VA",
	[DRM_AMDGPU_WAIT_CS] = "WAIT_CS",
	[DRM_AMDGPU_GEM_OP] = "GEM_OP",
	[DRM_AMDGPU_GEM_USERPTR] = "GEM_USERPTR",
	[DRM_AMDGPU_WAIT_FENCES] = "WAIT_FENCES",
	[DRM_AMDGPU_VM] = "VM",
	[DRM_AMDGPU_FENCE_TO_HANDLE] = "FENCE_TO_HANDLE",
	[DRM_AMDGPU_SCHED] = "SCHED",
	[DRM_AMDGPU_USERQ] = "USERQ",
	[DRM_AMDGPU_USERQ_SIGNAL] = "USERQ_SIGNAL",
	[DRM_AMDGPU_USERQ_WAIT] = "USERQ_WAIT",
};
static unsigned counts[DRM_COMMAND_END - DRM_COMMAND_BASE];
static unsigned gem_closes;
static _Atomic bool force_fence_timeout;
static _Atomic bool saw_fence_timeout;
static _Atomic bool inspect_submit;
static _Atomic unsigned inspected;
static _Atomic unsigned long refused_ioctl;
static _Atomic unsigned refusals;
static int submit_error;

static void check_submit(const union drm_amdgpu_cs *request)
{
	const uint64_t *chunks = (const void *)(uintptr_t)request->in.chunks;
	bool has_ib = false, has_residency = false, has_fence = false, has_dependency = false;
	CHECK(request->in.num_chunks && chunks);
	for (unsigned i = 0; i < request->in.num_chunks; i++) {
		const struct drm_amdgpu_cs_chunk *chunk = (const void *)(uintptr_t)chunks[i];
		const void *data = (const void *)(uintptr_t)chunk->chunk_data;
		CHECK(data && chunk->length_dw);
		if (chunk->chunk_id == AMDGPU_CHUNK_ID_IB) {
			const struct drm_amdgpu_cs_chunk_ib *ib = data;
			CHECK(chunk->length_dw >= sizeof(*ib) / 4);
			CHECK(ib->va_start && !(ib->va_start & 3) && ib->ib_bytes && !(ib->ib_bytes & 3));
			has_ib = true;
		} else if (chunk->chunk_id == AMDGPU_CHUNK_ID_BO_HANDLES) {
			const struct drm_amdgpu_bo_list_in *list = data;
			CHECK(chunk->length_dw >= sizeof(*list) / 4);
			CHECK(list->bo_number && list->bo_info_ptr);
			has_residency = true;
		} else if (chunk->chunk_id == AMDGPU_CHUNK_ID_SYNCOBJ_OUT ||
			   chunk->chunk_id == AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_SIGNAL) {
			has_fence = true;
		} else if (chunk->chunk_id == AMDGPU_CHUNK_ID_SYNCOBJ_TIMELINE_WAIT) {
			const struct drm_amdgpu_cs_chunk_syncobj *dependency = data;
			CHECK(chunk->length_dw >= sizeof(*dependency) / 4);
			has_dependency = dependency->point == 5 && dependency->handle != 0;
		}
	}
	CHECK(has_ib && has_residency && has_fence && has_dependency);
}

int __real_ioctl(int fd, unsigned long request, ...);
int __wrap_ioctl(int fd, unsigned long request, ...);

int __wrap_ioctl(int fd, unsigned long request, ...)
{
	va_list arguments;
	va_start(arguments, request);
	void *argument = va_arg(arguments, void *);
	va_end(arguments);
	unsigned number = _IOC_NR(request);
	if (_IOC_TYPE(request) == DRM_IOCTL_BASE && number >= DRM_COMMAND_BASE &&
	    number < DRM_COMMAND_END)
		__atomic_fetch_add(&counts[number - DRM_COMMAND_BASE], 1, __ATOMIC_RELAXED);
	if (request == DRM_IOCTL_GEM_CLOSE)
		__atomic_fetch_add(&gem_closes, 1, __ATOMIC_RELAXED);
	const unsigned long refusal = refused_ioctl;
	if (refusal && _IOC_TYPE(request) == DRM_IOCTL_BASE && number == _IOC_NR(refusal) &&
	    (refusal != DRM_IOCTL_AMDGPU_CTX ||
	     ((const union drm_amdgpu_ctx *)argument)->in.op == AMDGPU_CTX_OP_ALLOC_CTX) &&
	    (refusal != DRM_IOCTL_AMDGPU_GEM_VA ||
	     ((const struct drm_amdgpu_gem_va *)argument)->operation == AMDGPU_VA_OP_MAP)) {
		refusals++;
		errno = refusal == DRM_IOCTL_AMDGPU_GEM_VA ? EINVAL : ENOMEM;
		return -1;
	}
	if (request == DRM_IOCTL_AMDGPU_CS && inspect_submit) {
		check_submit(argument);
		inspected++;
		if (submit_error) {
			errno = submit_error;
			return -1;
		}
	}
	if (force_fence_timeout &&
	    (request == DRM_IOCTL_SYNCOBJ_WAIT || request == DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT)) {
		saw_fence_timeout = true;
		errno = ETIME;
		return -1;
	}
	return phoenix2_model_active() ? phoenix2_model_ioctl(fd, request, argument, __real_ioctl)
	                               : __real_ioctl(fd, request, argument);
}

/* How often the libdrm stand-in asked for the device: never would mean
 * another libdrm listed it. */
static unsigned listed;
static bool phoenix2;
extern bool stela_amdgpu_test_shim(void) __attribute__((weak));

/* What the image's Linux side answers through `stela_libc_drm_device`: the
 * one render node the shim shows. RADV takes the device's own IDs from
 * amdgpu's queries, not from this. */
unsigned int stela_libc_drm_devices(void)
{
	return 1;
}

void stela_libc_drm_device(unsigned int index, struct stela_libc_drm_device *device)
{
	CHECK(index == 0);
	listed++;
	memset(device, 0, sizeof(*device));
	device->vendor = 0x1002;
	device->device = phoenix2 ? 0x15c8 : 0x15e7;
	device->bus = 4;
}

/* What ACO made of each of a pipeline's executables: its instructions and
 * code bytes, from the pipeline's statistics. */
static void aco_code(VkDevice device, VkPipeline pipeline,
		     PFN_vkGetPipelineExecutablePropertiesKHR properties,
		     PFN_vkGetPipelineExecutableStatisticsKHR statistics_of, uint64_t *instructions,
		     uint64_t *code_bytes)
{
	const VkPipelineInfoKHR pipeline_info = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR,
		.pipeline = pipeline,
	};
	uint32_t executable_count = 0;
	VK(properties(device, &pipeline_info, &executable_count, NULL));
	CHECK(executable_count >= 1);
	*instructions = 0;
	*code_bytes = 0;
	for (uint32_t executable = 0; executable < executable_count; executable++) {
		const VkPipelineExecutableInfoKHR info = {
			.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR,
			.pipeline = pipeline,
			.executableIndex = executable,
		};
		VkPipelineExecutableStatisticKHR statistics[64];
		uint32_t statistic_count = 64;
		for (uint32_t i = 0; i < statistic_count; i++)
			statistics[i] = (VkPipelineExecutableStatisticKHR){
				.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR,
			};
		VkResult result = statistics_of(device, &info, &statistic_count, statistics);
		CHECK(result == VK_SUCCESS || result == VK_INCOMPLETE);
		for (uint32_t i = 0; i < statistic_count; i++) {
			if (statistics[i].format != VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR)
				continue;
			if (!strcmp(statistics[i].name, "Instructions"))
				*instructions += statistics[i].value.u64;
			else if (!strcmp(statistics[i].name, "Code size"))
				*code_bytes += statistics[i].value.u64;
		}
	}
}

/* The SPIR-V shader's work as the Metal device's compiler gives it: NIR made
 * with the device's options, its buffer reached through a 64-bit address in
 * push constants, as Metal's buffers are, with no descriptor. */
static nir_shader *nir_shader_of(const nir_shader_compiler_options *options)
{
	nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, options, "stela_radv_nir");
	b.shader->info.workgroup_size[0] = 64;
	nir_def *constants = nir_load_push_constant(&b, 2, 32, nir_imm_int(&b, 0), .range = 8);
	nir_def *base = nir_pack_64_2x32(&b, constants);
	nir_def *index =
		nir_iadd(&b, nir_imul_imm(&b, nir_channel(&b, nir_load_workgroup_id(&b), 0), 64),
			 nir_load_local_invocation_index(&b));
	nir_def *address = nir_iadd(&b, base, nir_u2u64(&b, nir_imul_imm(&b, index, 4)));
	nir_def *value = nir_load_global(&b, 1, 32, address, .align_mul = 4);
	nir_store_global(&b, nir_iadd(&b, nir_imul_imm(&b, value, 3), index), address,
			 .align_mul = 4);
	return b.shader;
}

/* Optional input generated by the AIR qualification fixture against these
 * exact Mesa archives. This pipeline stays on the compilation path. */
static void
compile_air_fixture(const char *path, VkDevice device, VkPipelineLayout layout,
		    const nir_shader_compiler_options *compute, PFN_vkGetDeviceProcAddr proc)
{
	unsigned char data[64 * 1024];
	FILE *file = fopen(path, "rb");
	CHECK(file);
	size_t size = fread(data, 1, sizeof(data), file);
	CHECK(size && size < sizeof(data) && !ferror(file) && !fclose(file));
	struct blob_reader reader;
	blob_reader_init(&reader, data, size);
	nir_shader *nir = nir_deserialize(NULL, compute, &reader);
	CHECK(nir && !reader.overrun && nir->info.stage == MESA_SHADER_COMPUTE);
	nir_validate_shader(nir, "Synthetic AIR on hosted RADV");
	const VkPipelineShaderStageNirCreateInfoMESA stage = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_NIR_CREATE_INFO_MESA, .nir = nir,
	};
	PFN_vkCreateComputePipelines create =
		(PFN_vkCreateComputePipelines)proc(device, "vkCreateComputePipelines");
	PFN_vkDestroyPipeline destroy = (PFN_vkDestroyPipeline)proc(device, "vkDestroyPipeline");
	PFN_vkGetPipelineExecutablePropertiesKHR properties =
		(PFN_vkGetPipelineExecutablePropertiesKHR)proc(device, "vkGetPipelineExecutablePropertiesKHR");
	PFN_vkGetPipelineExecutableStatisticsKHR statistics =
		(PFN_vkGetPipelineExecutableStatisticsKHR)proc(device, "vkGetPipelineExecutableStatisticsKHR");
	CHECK(create && destroy && properties && statistics);
	unsigned submissions = counts[DRM_AMDGPU_CS];
	for (unsigned width = 32; width <= 64; width *= 2) {
		const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo subgroup = {
			.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
			.pNext = &stage, .requiredSubgroupSize = width,
		};
		const VkComputePipelineCreateInfo info = {
			.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
			.flags = VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR,
			.stage = {
				.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
				.pNext = &subgroup, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .pName = "main",
			},
			.layout = layout,
		};
		VkPipeline pipeline;
		VK(create(device, VK_NULL_HANDLE, 1, &info, NULL, &pipeline));
		const VkPipelineInfoKHR query = {
			.sType = VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, .pipeline = pipeline,
		};
		VkPipelineExecutablePropertiesKHR props = {
			.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR,
		};
		uint32_t count = 1;
		VK(properties(device, &query, &count, &props));
		CHECK(count == 1 && props.subgroupSize == width);
		uint64_t instructions, bytes;
		aco_code(device, pipeline, properties, statistics, &instructions, &bytes);
		CHECK(instructions >= 3 && bytes > 0);
		printf("Synthetic AIR -> RADV -> ACO: wave%u, %llu instructions, %llu bytes\n",
		       props.subgroupSize, (unsigned long long)instructions, (unsigned long long)bytes);
		destroy(device, pipeline, NULL);
	}
	CHECK(counts[DRM_AMDGPU_CS] == submissions);
	ralloc_free(nir);
}

#define LOAD(instance, name) PFN_##name name = (PFN_##name)vk_icdGetInstanceProcAddr(instance, #name)

/* Feed the application cache across separate processes and build IDs. */
static void qualify_pipeline_cache(VkDevice device, PFN_vkGetDeviceProcAddr get_proc,
                                   VkComputePipelineCreateInfo pipeline_info)
{
	const char *path = getenv("STELA_RADV_TEST_CACHE");
	if (!path)
		return;

	const char *mode = getenv("STELA_RADV_TEST_CACHE_MODE");
	CHECK(mode && (!strcmp(mode, "write") || !strcmp(mode, "hit") || !strcmp(mode, "miss")));
	bool write = !strcmp(mode, "write");
	PFN_vkCreatePipelineCache create_cache =
		(PFN_vkCreatePipelineCache)get_proc(device, "vkCreatePipelineCache");
	PFN_vkGetPipelineCacheData get_cache =
		(PFN_vkGetPipelineCacheData)get_proc(device, "vkGetPipelineCacheData");
	PFN_vkDestroyPipelineCache destroy_cache =
		(PFN_vkDestroyPipelineCache)get_proc(device, "vkDestroyPipelineCache");
	PFN_vkCreateComputePipelines create_pipeline =
		(PFN_vkCreateComputePipelines)get_proc(device, "vkCreateComputePipelines");
	PFN_vkDestroyPipeline destroy_pipeline =
		(PFN_vkDestroyPipeline)get_proc(device, "vkDestroyPipeline");
	CHECK(create_cache && get_cache && destroy_cache && create_pipeline && destroy_pipeline);

	unsigned char *data = NULL;
	size_t size = 0;
	if (!write) {
		FILE *input = fopen(path, "rb");
		CHECK(input && fseek(input, 0, SEEK_END) == 0);
		long length = ftell(input);
		CHECK(length > (long)sizeof(VkPipelineCacheHeaderVersionOne) && length < (1 << 20));
		CHECK(fseek(input, 0, SEEK_SET) == 0);
		size = (size_t)length;
		data = malloc(size);
		CHECK(data && fread(data, 1, size, input) == size && fclose(input) == 0);
	}
	VkPipelineCache cache;
	VkPipelineCacheCreateInfo cache_info = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
		.initialDataSize = size,
		.pInitialData = data,
	};
	VK(create_cache(device, &cache_info, NULL, &cache));
	free(data);

	VkPipelineCreationFeedback feedback = {0};
	VkPipelineCreationFeedbackCreateInfo feedback_info = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO,
		.pPipelineCreationFeedback = &feedback,
	};
	pipeline_info.flags = 0;
	pipeline_info.pNext = &feedback_info;
	VkPipeline pipeline;
	VK(create_pipeline(device, cache, 1, &pipeline_info, NULL, &pipeline));
	CHECK(feedback.flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT);
	bool hit = feedback.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT;
	CHECK(hit == (strcmp(mode, "hit") == 0));
	if (write) {
		VK(get_cache(device, cache, &size, NULL));
		CHECK(size > sizeof(VkPipelineCacheHeaderVersionOne));
		data = malloc(size);
		CHECK(data);
		VK(get_cache(device, cache, &size, data));
		FILE *output = fopen(path, "wb");
		CHECK(output && fwrite(data, 1, size, output) == size && fclose(output) == 0);
		free(data);
	}
	printf("RADV application pipeline cache: %s\n", mode);
	destroy_pipeline(device, pipeline, NULL);
	destroy_cache(device, cache, NULL);
}

int main(int argc, char **argv)
{
	CHECK(argc == 2 || argc == 3 || argc == 6 || argc == 7);
	const bool dependent = argc == 7;
	const bool execution = argc >= 6;
	const char *fault = argc == 3 ? argv[2] : "";
	CHECK(stela_amdgpu_test_shim && stela_amdgpu_test_shim());
	phoenix2 = !strcmp(argv[1], "phoenix2");
	if (execution) {
		CHECK(phoenix2 && !strcmp(argv[2], dependent ? "dependent" : "execute"));
		CHECK(!strcmp(argv[3], "32") || !strcmp(argv[3], "64"));
		CHECK(access("/dev/dri", F_OK) == -1 && errno == ENOENT);
		phoenix2_model_start(argv[4], dependent);
	}
	VkPhysicalDeviceType expected_type = !strcmp(argv[1], "discrete")
						     ? VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU
						     : VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;

	LOAD(NULL, vkCreateInstance);
	const VkApplicationInfo application = {
		.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
		.apiVersion = VK_API_VERSION_1_3,
	};
	VkInstance instance;
	VK(vkCreateInstance(
		&(VkInstanceCreateInfo){
			.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
			.pApplicationInfo = &application,
		},
		NULL, &instance));
	LOAD(instance, vkEnumeratePhysicalDevices);
	LOAD(instance, vkGetPhysicalDeviceProperties2);
	LOAD(instance, vkGetPhysicalDeviceQueueFamilyProperties);
	LOAD(instance, vkGetPhysicalDeviceMemoryProperties);
	LOAD(instance, vkCreateDevice);
	LOAD(instance, vkGetDeviceProcAddr);
	LOAD(instance, vkDestroyInstance);

	uint32_t count = 0;
	VK(vkEnumeratePhysicalDevices(instance, &count, NULL));
	CHECK(count == 1);
	VkPhysicalDevice physical;
	VK(vkEnumeratePhysicalDevices(instance, &count, &physical));
	CHECK(listed > 0);

	VkPhysicalDeviceIDProperties ids = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES,
	};
	VkPhysicalDeviceDriverProperties driver = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES,
		.pNext = &ids,
	};
	VkPhysicalDeviceProperties2 properties = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
		.pNext = &driver,
	};
	vkGetPhysicalDeviceProperties2(physical, &properties);
	CHECK(properties.properties.vendorID == 0x1002);
	CHECK(properties.properties.deviceType == expected_type);
	CHECK(driver.driverID == VK_DRIVER_ID_MESA_RADV);

	/* Verify RADV driver, device, and pipeline-cache UUIDs are populated and stable. */
	static const uint8_t zero_uuid[VK_UUID_SIZE] = {0};
	static const uint8_t amd_driver_uuid[VK_UUID_SIZE] = "AMD-MESA-DRV";
	CHECK(memcmp(ids.driverUUID, amd_driver_uuid, VK_UUID_SIZE) == 0);
	CHECK(memcmp(ids.deviceUUID, zero_uuid, VK_UUID_SIZE) != 0);
	CHECK(memcmp(properties.properties.pipelineCacheUUID, zero_uuid, VK_UUID_SIZE) != 0);
	VkPhysicalDeviceIDProperties ids_again = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES,
	};
	VkPhysicalDeviceProperties2 properties_again = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
		.pNext = &ids_again,
	};
	vkGetPhysicalDeviceProperties2(physical, &properties_again);
	CHECK(memcmp(ids.driverUUID, ids_again.driverUUID, VK_UUID_SIZE) == 0);
	CHECK(memcmp(ids.deviceUUID, ids_again.deviceUUID, VK_UUID_SIZE) == 0);
	CHECK(memcmp(properties.properties.pipelineCacheUUID,
		     properties_again.properties.pipelineCacheUUID, VK_UUID_SIZE) == 0);
	if (phoenix2) {
		VK_FROM_HANDLE(radv_physical_device, radv, physical);
		CHECK(properties.properties.deviceID == 0x15c8);
		CHECK(radv->info.family == CHIP_PHOENIX2);
		CHECK(radv->info.gfx_level == GFX11);
		CHECK(radv->info.num_cu == 4);
		CHECK(!radv->info.has_dedicated_vram);
		CHECK(radv->info.has_timeline_syncobj);
		LOAD(instance, vkGetPhysicalDeviceExternalSemaphoreProperties);
		const VkSemaphoreTypeCreateInfo timeline = {
			.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
			.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
		};
		const VkPhysicalDeviceExternalSemaphoreInfo external = {
			.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,
			.pNext = &timeline,
			.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
		};
		VkExternalSemaphoreProperties handles = {
			.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES,
		};
		vkGetPhysicalDeviceExternalSemaphoreProperties(physical, &external, &handles);
		printf("Phoenix2 RADV timeline syncobj: yes, Vulkan opaque FD export: %s\n",
		       (handles.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT) &&
		       (handles.compatibleHandleTypes & VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT)
			       ? "advertised"
			       : "unavailable");
		printf("Phoenix2 RADV pipelineCacheUUID: ");
		for (size_t i = 0; i < VK_UUID_SIZE; i++)
			printf("%02x", properties.properties.pipelineCacheUUID[i]);
		printf("\n");
	}

	/* The hook answers one set per stage, and none past Mesa's stages. */
	const void *options[STAGES];
	for (unsigned stage = 0; stage < STAGES; stage++) {
		options[stage] = stela_radv_nir_options(physical, stage);
		CHECK(options[stage]);
		for (unsigned other = 0; other < stage; other++)
			CHECK(options[other] != options[stage]);
	}
	CHECK(!stela_radv_nir_options(physical, MESA_ALL_SHADER_STAGES));

	uint32_t families = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(physical, &families, NULL);
	VkQueueFamilyProperties family_properties[8];
	CHECK(families && families <= 8);
	vkGetPhysicalDeviceQueueFamilyProperties(physical, &families, family_properties);
	uint32_t family = 0;
	while (family < families && !(family_properties[family].queueFlags & VK_QUEUE_COMPUTE_BIT))
		family++;
	CHECK(family < families);

	const char *air_path = getenv("STELA_AIR_QUAL_NIR");
	CHECK(!air_path || phoenix2);
	VkPhysicalDeviceBufferDeviceAddressFeatures buffer_address = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES,
		.bufferDeviceAddress = VK_TRUE,
	};
	VkPhysicalDeviceSubgroupSizeControlFeatures subgroup_control = {
		.pNext = execution ? &buffer_address : NULL,
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES,
		.subgroupSizeControl = VK_TRUE,
	};
	VkPhysicalDeviceTimelineSemaphoreFeatures timeline = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
		.timelineSemaphore = VK_TRUE,
		.pNext = air_path || execution ? &subgroup_control : NULL,
	};
	VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR executables = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR,
		.pNext = phoenix2 ? &timeline : NULL,
		.pipelineExecutableInfo = VK_TRUE,
	};
	const char *extensions[] = {VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME};
	VkDevice device;
	const VkDeviceCreateInfo device_info = {
		.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
		.pNext = &executables,
		.queueCreateInfoCount = 1,
		.pQueueCreateInfos = &(VkDeviceQueueCreateInfo){
			.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
			.queueFamilyIndex = family,
			.queueCount = 1,
			.pQueuePriorities = (float[]){1.0f},
		},
		.enabledExtensionCount = 1,
		.ppEnabledExtensionNames = extensions,
	};
	if (!strcmp(fault, "context")) {
		CHECK(phoenix2);
		refused_ioctl = DRM_IOCTL_AMDGPU_CTX;
		VkResult refused = vkCreateDevice(physical, &device_info, NULL, &device);
		refused_ioctl = 0;
		CHECK(refused < VK_SUCCESS && refusals > 0);
		printf("Phoenix2 context creation failed with VkResult %d, retrying\n", refused);
	}
	VK(vkCreateDevice(physical, &device_info, NULL, &device));
	if (execution) {
		int result = dependent
			? phoenix2_dependent(physical, device, family, vkGetDeviceProcAddr,
			                     vkGetPhysicalDeviceMemoryProperties,
			                     options[MESA_SHADER_COMPUTE], atoi(argv[3]), argv[5], argv[6])
			: phoenix2_execute(physical, device, family, vkGetDeviceProcAddr,
		                              vkGetPhysicalDeviceMemoryProperties,
		                              options[MESA_SHADER_COMPUTE], atoi(argv[3]), argv[5]);
		PFN_vkDestroyDevice destroy = (PFN_vkDestroyDevice)vkGetDeviceProcAddr(device, "vkDestroyDevice");
		destroy(device, NULL);
		vkDestroyInstance(instance, NULL);
		return phoenix2_model_finish() ? result : 1;
	}
#define DEVICE(name) PFN_##name name = (PFN_##name)vkGetDeviceProcAddr(device, #name)
	DEVICE(vkGetDeviceQueue);
	DEVICE(vkCreateShaderModule);
	DEVICE(vkCreateDescriptorSetLayout);
	DEVICE(vkCreatePipelineLayout);
	DEVICE(vkCreateComputePipelines);
	DEVICE(vkGetPipelineExecutablePropertiesKHR);
	DEVICE(vkGetPipelineExecutableStatisticsKHR);
	DEVICE(vkCreateBuffer);
	DEVICE(vkGetBufferMemoryRequirements);
	DEVICE(vkAllocateMemory);
	DEVICE(vkBindBufferMemory);
	DEVICE(vkMapMemory);
	DEVICE(vkUnmapMemory);
	DEVICE(vkCreateDescriptorPool);
	DEVICE(vkAllocateDescriptorSets);
	DEVICE(vkUpdateDescriptorSets);
	DEVICE(vkCreateCommandPool);
	DEVICE(vkAllocateCommandBuffers);
	DEVICE(vkBeginCommandBuffer);
	DEVICE(vkCmdBindPipeline);
	DEVICE(vkCmdBindDescriptorSets);
	DEVICE(vkCmdDispatch);
	DEVICE(vkEndCommandBuffer);
	DEVICE(vkCreateFence);
	DEVICE(vkCreateSemaphore);
	DEVICE(vkDestroySemaphore);
	DEVICE(vkQueueSubmit);
	DEVICE(vkWaitForFences);
	DEVICE(vkDeviceWaitIdle);
	DEVICE(vkDestroyFence);
	DEVICE(vkDestroyCommandPool);
	DEVICE(vkDestroyDescriptorPool);
	DEVICE(vkFreeMemory);
	DEVICE(vkDestroyBuffer);
	DEVICE(vkDestroyPipeline);
	DEVICE(vkDestroyPipelineLayout);
	DEVICE(vkDestroyDescriptorSetLayout);
	DEVICE(vkDestroyShaderModule);
	DEVICE(vkDestroyDevice);
	VkQueue queue;
	vkGetDeviceQueue(device, family, 0, &queue);

	VkShaderModule module;
	VK(vkCreateShaderModule(device,
				&(VkShaderModuleCreateInfo){
					.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
					.codeSize = sizeof(stela_radv_device_spirv),
					.pCode = stela_radv_device_spirv,
				},
				NULL, &module));
	VkDescriptorSetLayout set_layout;
	VK(vkCreateDescriptorSetLayout(
		device,
		&(VkDescriptorSetLayoutCreateInfo){
			.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
			.bindingCount = 1,
			.pBindings =
				&(VkDescriptorSetLayoutBinding){
					.binding = 0,
					.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
					.descriptorCount = 1,
					.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
				},
		},
		NULL, &set_layout));
	VkPipelineLayout layout;
	VK(vkCreatePipelineLayout(device,
				  &(VkPipelineLayoutCreateInfo){
					  .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
					  .setLayoutCount = 1,
					  .pSetLayouts = &set_layout,
				  },
				  NULL, &layout));
	const VkComputePipelineCreateInfo pipeline_info = {
		.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
		.flags = VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR,
		.stage =
			{
				.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
				.stage = VK_SHADER_STAGE_COMPUTE_BIT,
				.module = module,
				.pName = "main",
			},
		.layout = layout,
	};
	qualify_pipeline_cache(device, vkGetDeviceProcAddr, pipeline_info);
	VkPipeline pipeline;
	VK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &pipeline));

	/* ACO's code: each executable's instruction count and code bytes. */
	uint64_t instructions, code_bytes;
	aco_code(device, pipeline, vkGetPipelineExecutablePropertiesKHR,
		 vkGetPipelineExecutableStatisticsKHR, &instructions, &code_bytes);
	CHECK(instructions > 0 && code_bytes > 0);

	/* One dispatch over a host-visible buffer, submitted and waited for. */
	const VkDeviceSize bytes = 64 * sizeof(uint32_t);
	VkBuffer buffer;
	VK(vkCreateBuffer(device,
			  &(VkBufferCreateInfo){
				  .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
				  .size = bytes,
				  .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
			  },
			  NULL, &buffer));
	VkMemoryRequirements requirements;
	vkGetBufferMemoryRequirements(device, buffer, &requirements);
	VkPhysicalDeviceMemoryProperties memory;
	vkGetPhysicalDeviceMemoryProperties(physical, &memory);
	uint32_t type = 0;
	const VkMemoryPropertyFlags visible =
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	while (type < memory.memoryTypeCount &&
	       (!(requirements.memoryTypeBits & (1u << type)) ||
		(memory.memoryTypes[type].propertyFlags & visible) != visible))
		type++;
	CHECK(type < memory.memoryTypeCount);
	VkDeviceMemory allocation;
	VkMemoryAllocateInfo allocation_info = {
		.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
		.allocationSize = requirements.size,
		.memoryTypeIndex = type,
	};
	if (!strcmp(fault, "allocation") || !strcmp(fault, "gpu-va")) {
		CHECK(phoenix2);
		/* Force a new backing allocation instead of an already mapped slab. */
		allocation_info.allocationSize += 8 * 1024 * 1024;
		const bool va_fault = !strcmp(fault, "gpu-va");
		const unsigned closes = __atomic_load_n(&gem_closes, __ATOMIC_RELAXED);
		refused_ioctl = va_fault ? DRM_IOCTL_AMDGPU_GEM_VA : DRM_IOCTL_AMDGPU_GEM_CREATE;
		VkResult refused = vkAllocateMemory(device, &allocation_info, NULL, &allocation);
		refused_ioctl = 0;
		CHECK(refused < VK_SUCCESS && refusals > 0);
		CHECK(!va_fault || __atomic_load_n(&gem_closes, __ATOMIC_RELAXED) > closes);
		printf("Phoenix2 %s failed with VkResult %d, retrying\n", fault, refused);
	}
	VK(vkAllocateMemory(device, &allocation_info, NULL, &allocation));
	VK(vkBindBufferMemory(device, buffer, allocation, 0));
	uint32_t *values;
	VK(vkMapMemory(device, allocation, 0, bytes, 0, (void **)&values));
	for (uint32_t i = 0; i < 64; i++)
		values[i] = i;

	VkDescriptorPool pool;
	VK(vkCreateDescriptorPool(device,
				  &(VkDescriptorPoolCreateInfo){
					  .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
					  .maxSets = 1,
					  .poolSizeCount = 1,
					  .pPoolSizes =
						  &(VkDescriptorPoolSize){
							  .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
							  .descriptorCount = 1,
						  },
				  },
				  NULL, &pool));
	VkDescriptorSet set;
	VK(vkAllocateDescriptorSets(device,
				    &(VkDescriptorSetAllocateInfo){
					    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
					    .descriptorPool = pool,
					    .descriptorSetCount = 1,
					    .pSetLayouts = &set_layout,
				    },
				    &set));
	vkUpdateDescriptorSets(device, 1,
			       &(VkWriteDescriptorSet){
				       .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
				       .dstSet = set,
				       .descriptorCount = 1,
				       .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
				       .pBufferInfo =
					       &(VkDescriptorBufferInfo){
						       .buffer = buffer,
						       .range = bytes,
					       },
			       },
			       0, NULL);
	VkCommandPool commands;
	VK(vkCreateCommandPool(device,
			       &(VkCommandPoolCreateInfo){
				       .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
				       .queueFamilyIndex = family,
			       },
			       NULL, &commands));
	VkCommandBuffer command_buffer;
	VK(vkAllocateCommandBuffers(device,
				    &(VkCommandBufferAllocateInfo){
					    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
					    .commandPool = commands,
					    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
					    .commandBufferCount = 1,
				    },
				    &command_buffer));
	VK(vkBeginCommandBuffer(command_buffer,
				&(VkCommandBufferBeginInfo){
					.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
					.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
				}));
	vkCmdBindPipeline(command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
	vkCmdBindDescriptorSets(command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set,
				0, NULL);
	vkCmdDispatch(command_buffer, 1, 1, 1);
	VK(vkEndCommandBuffer(command_buffer));
	VkFence fence;
	VK(vkCreateFence(device,
			 &(VkFenceCreateInfo){
				 .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
			 },
			 NULL, &fence));
	VkSemaphore dependency = VK_NULL_HANDLE;
	const uint64_t dependency_point = 5;
	const VkPipelineStageFlags stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
	const VkTimelineSemaphoreSubmitInfo wait_for_dependency = {
		.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
		.waitSemaphoreValueCount = 1,
		.pWaitSemaphoreValues = &dependency_point,
	};
	if (phoenix2) {
		const VkSemaphoreTypeCreateInfo type_info = {
			.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
			.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
			.initialValue = dependency_point,
		};
		const VkSemaphoreCreateInfo semaphore_info = {
			.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
			.pNext = &type_info,
		};
		VK(vkCreateSemaphore(device, &semaphore_info, NULL, &dependency));
		force_fence_timeout = true;
		CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, 0) == VK_TIMEOUT);
		force_fence_timeout = false;
		CHECK(saw_fence_timeout);
	}
	if (argc == 3) {
		CHECK(phoenix2);
		if (!strcmp(fault, "rejected"))
			submit_error = EINVAL;
		else if (!strcmp(fault, "unavailable"))
			submit_error = ECANCELED;
		else
			CHECK(refusals > 0);
	}
	inspect_submit = phoenix2;
	VkResult submitted = vkQueueSubmit(queue, 1,
			 &(VkSubmitInfo){
				 .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
				 .pNext = phoenix2 ? &wait_for_dependency : NULL,
				 .waitSemaphoreCount = phoenix2 ? 1 : 0,
				 .pWaitSemaphores = &dependency,
				 .pWaitDstStageMask = &stages,
				 .commandBufferCount = 1,
				 .pCommandBuffers = &command_buffer,
			 },
			 fence);
	inspect_submit = false;
	CHECK(!phoenix2 || inspected > 0);
	if (submit_error) {
		printf("Phoenix2 first-submit %s propagated as VkResult %d\n", fault, submitted);
		CHECK(submitted == VK_ERROR_DEVICE_LOST);
		goto cleanup;
	}
	VK(submitted);
	if (phoenix2) {
		const unsigned closes = __atomic_load_n(&gem_closes, __ATOMIC_RELAXED);
		saw_fence_timeout = false;
		force_fence_timeout = true;
		CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, 0) == VK_TIMEOUT);
		force_fence_timeout = false;
		CHECK(saw_fence_timeout && closes == __atomic_load_n(&gem_closes, __ATOMIC_RELAXED));
	}
	VK(vkWaitForFences(device, 1, &fence, VK_TRUE, 10ull * 1000 * 1000 * 1000));
	VK(vkDeviceWaitIdle(device));
	CHECK(counts[DRM_AMDGPU_CS] > 0);
	for (uint32_t i = 0; i < 64; i++)
		CHECK(values[i] == i);

	/* The same work given as NIR, compiled by ACO; RADV compiles a clone
	 * with the device's options and leaves the caller's shader as it was. */
	const nir_shader_compiler_options *compute = options[MESA_SHADER_COMPUTE];
	nir_shader *nir = nir_shader_of(compute);
	VkPipelineLayout nir_layout;
	VK(vkCreatePipelineLayout(device,
				  &(VkPipelineLayoutCreateInfo){
					  .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
					  .pushConstantRangeCount = 1,
					  .pPushConstantRanges =
						  &(VkPushConstantRange){
							  .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
							  .size = 8,
						  },
				  },
				  NULL, &nir_layout));
	const VkPipelineShaderStageNirCreateInfoMESA nir_stage = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_NIR_CREATE_INFO_MESA,
		.nir = nir,
	};
	VkPipeline nir_pipeline;
	VK(vkCreateComputePipelines(
		device, VK_NULL_HANDLE, 1,
		&(VkComputePipelineCreateInfo){
			.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
			.flags = VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR,
			.stage =
				{
					.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
					.pNext = &nir_stage,
					.stage = VK_SHADER_STAGE_COMPUTE_BIT,
					.pName = "main",
				},
			.layout = nir_layout,
		},
		NULL, &nir_pipeline));
	CHECK(nir->options == compute);
	uint64_t nir_instructions, nir_code_bytes;
	aco_code(device, nir_pipeline, vkGetPipelineExecutablePropertiesKHR,
		 vkGetPipelineExecutableStatisticsKHR, &nir_instructions, &nir_code_bytes);
	/* A load, a multiply-add and a store at least: not an empty program. */
	CHECK(nir_instructions >= 3 && nir_code_bytes > 0);
	if (air_path)
		compile_air_fixture(air_path, device, nir_layout, compute, vkGetDeviceProcAddr);
	vkDestroyPipeline(device, nir_pipeline, NULL);
	vkDestroyPipelineLayout(device, nir_layout, NULL);
	ralloc_free(nir);

cleanup:
	vkDestroySemaphore(device, dependency, NULL);
	vkDestroyFence(device, fence, NULL);
	vkDestroyCommandPool(device, commands, NULL);
	vkDestroyDescriptorPool(device, pool, NULL);
	vkUnmapMemory(device, allocation);
	vkDestroyBuffer(device, buffer, NULL);
	vkFreeMemory(device, allocation, NULL);
	vkDestroyPipeline(device, pipeline, NULL);
	vkDestroyPipelineLayout(device, layout, NULL);
	vkDestroyDescriptorSetLayout(device, set_layout, NULL);
	vkDestroyShaderModule(device, module, NULL);
	vkDestroyDevice(device, NULL);
	vkDestroyInstance(instance, NULL);
	CHECK(gem_closes > 0);
	if (submit_error)
		return 0;
	printf("RADV on amdgpu: %s (0x%04x, %s), NIR options for %u stages, compute pipeline of "
	       "%llu instructions in %llu bytes, one dispatch submitted, NIR pipeline of %llu "
	       "instructions in %llu bytes\n",
	       properties.properties.deviceName, properties.properties.deviceID, argv[1], STAGES,
	       (unsigned long long)instructions, (unsigned long long)code_bytes,
	       (unsigned long long)nir_instructions, (unsigned long long)nir_code_bytes);
	printf("amdgpu ioctls:");
	for (unsigned number = 0; number < sizeof(counts) / sizeof(counts[0]); number++) {
		if (!counts[number])
			continue;
		if (number < sizeof(names) / sizeof(names[0]) && names[number])
			printf(" %s=%u", names[number], counts[number]);
		else
			printf(" 0x%02x=%u", number, counts[number]);
	}
	printf("\n");
	return 0;
}
