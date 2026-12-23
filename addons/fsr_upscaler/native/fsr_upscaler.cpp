// SPDX-License-Identifier: MIT
// Written by an AI (Claude), see "Made with AI" in README.md.
//
// FSR upscaler for Godot (Windows, Vulkan, Forward+).
//
// One small DLL with two faces:
//   1. a GDExtension (class FsrNative, static methods only) that GDScript uses
//      to create AMD FSR contexts and to queue one upscale per frame, and
//   2. an ordinary Vulkan layer. Godot has no way to hand its command buffer
//      to other code; the layer sees every command, so an RD compute dispatch
//      with a known push constant (the "marker") can be replaced by
//      ffxDispatch on that very command buffer. The layer also
//      switches on the device features FSR's shaders need and Godot does not
//      ask for: a list for FSR 4 on AMD cards, one extension for FSR 3.1 on
//      all others.
//
// The layer is activated through the Vulkan loader's documented environment
// variables, set in this process before Godot creates its Vulkan instance and
// removed afterwards. Nothing is patched in memory.
//
// Everything here fails soft: no layer, no AMD DLL, no context -> the caller
// keeps using the engine's own upscaler.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#include "ffx/api/include/ffx_api.h"
#include "ffx/api/include/ffx_api_types.h"
#include "ffx/api/include/vk/ffx_api_vk.h"
#include "ffx/upscalers/include/ffx_upscale.h"

struct ffxFunctions {
	PfnFfxCreateContext CreateContext;
	PfnFfxDestroyContext DestroyContext;
	PfnFfxConfigure Configure;
	PfnFfxQuery Query;
	PfnFfxDispatch Dispatch;
};

#include "gdextension_interface.h"

#define LAYER_NAME "VK_LAYER_GODOT_fsr_upscaler"
#define EXPORT extern "C" __declspec(dllexport)

// ---------------------------------------------------------------------------
// Shared state
// ---------------------------------------------------------------------------

static HMODULE g_module = nullptr;
static wchar_t g_dir[MAX_PATH] = {}; // folder of this DLL, with trailing backslash
static char g_error[512] = "";
static char g_report[2048] = "";

static void set_error(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(g_error, sizeof(g_error), fmt, ap);
	va_end(ap);
}

static void report(const char *fmt, ...) {
	size_t n = strlen(g_report);
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(g_report + n, sizeof(g_report) - n, fmt, ap);
	va_end(ap);
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
	if (reason == DLL_PROCESS_ATTACH) {
		g_module = module;
		DisableThreadLibraryCalls(module);
		// Empty when too long for the file names below (see layer_enable).
		const DWORD n = GetModuleFileNameW(module, g_dir, MAX_PATH);
		wchar_t *slash = wcsrchr(g_dir, L'\\');
		if (n < MAX_PATH && slash && slash - g_dir < MAX_PATH - 40) {
			slash[1] = 0;
		} else {
			g_dir[0] = 0;
		}
	}
	return TRUE;
}

// ---------------------------------------------------------------------------
// Start-up guard: a small file that says which risky step was running. When
// the last run died inside one, the upscaler stays off until the player picks
// it again (FsrNative.guard_reset).
//   %APPDATA%\Godot\fsr_upscaler\<exe name>.state :  "<phase> <pid> <off>"
// ---------------------------------------------------------------------------

enum GuardPhase { PHASE_IDLE = 0, PHASE_LAYER = 1, PHASE_CONTEXT = 2 };
static wchar_t g_guard_path[MAX_PATH] = {};
static int g_guard_off = 0;
static int g_guard_phase = PHASE_IDLE;

static bool guard_find_path() {
	wchar_t base[MAX_PATH], exe[MAX_PATH];
	DWORD n = GetEnvironmentVariableW(L"APPDATA", base, MAX_PATH);
	if (n == 0 || n > MAX_PATH - 90) {
		return false;
	}
	GetModuleFileNameW(nullptr, exe, MAX_PATH);
	const wchar_t *name = wcsrchr(exe, L'\\');
	name = name ? name + 1 : exe;
	wcscat_s(base, L"\\Godot");
	CreateDirectoryW(base, nullptr);
	wcscat_s(base, L"\\fsr_upscaler");
	CreateDirectoryW(base, nullptr);
	return swprintf_s(g_guard_path, L"%s\\%.60s.state", base, name) > 0;
}

static void guard_write(int phase) {
	g_guard_phase = phase;
	if (!g_guard_path[0]) {
		return;
	}
	HANDLE f = CreateFileW(g_guard_path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (f == INVALID_HANDLE_VALUE) {
		return;
	}
	char text[64];
	int len = sprintf_s(text, "%d %lu %d\n", phase, GetCurrentProcessId(), g_guard_off);
	DWORD done = 0;
	WriteFile(f, text, (DWORD)len, &done, nullptr);
	CloseHandle(f);
}

static void guard_read() {
	HANDLE f = CreateFileW(g_guard_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
	if (f == INVALID_HANDLE_VALUE) {
		return;
	}
	char text[64] = {};
	DWORD done = 0;
	ReadFile(f, text, sizeof(text) - 1, &done, nullptr);
	CloseHandle(f);
	int phase = 0, off = 0;
	unsigned long pid = 0;
	if (sscanf_s(text, "%d %lu %d", &phase, &pid, &off) != 3) {
		return;
	}
	g_guard_off = off;
	if (phase != PHASE_IDLE && !off) {
		// Another copy of the game may simply be starting right now.
		HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
		DWORD code = 0;
		bool alive = p && GetExitCodeProcess(p, &code) && code == STILL_ACTIVE && pid != GetCurrentProcessId();
		if (p) {
			CloseHandle(p);
		}
		if (!alive) {
			g_guard_off = phase;
		}
	}
}

// ---------------------------------------------------------------------------
// Vulkan layer
// ---------------------------------------------------------------------------

struct Instance {
	void *key;
	VkInstance handle;
	PFN_vkGetInstanceProcAddr gipa;
	PFN_vkDestroyInstance destroy;
};

struct Device {
	void *key;
	VkDevice handle;
	VkPhysicalDevice physical;
	PFN_vkGetDeviceProcAddr gdpa;
	PFN_vkDestroyDevice destroy;
	PFN_vkCmdDispatch dispatch;
	PFN_vkCmdPushConstants push_constants;
	int level; // features beyond Godot's: 0 none, 1 what FSR 3.1 needs, 2 all of FSR 4's
};

static const int MAX_OBJECTS = 8;
static Instance g_instances[MAX_OBJECTS];
static Device g_devices[MAX_OBJECTS];
static SRWLOCK g_lock = SRWLOCK_INIT;

// Dispatchable handles start with the loader's dispatch table pointer; it is
// the same for a device and everything made from it.
static inline void *key_of(const void *handle) {
	return *(void *const *)handle;
}

template <typename T>
static T *find(T *list, void *key) {
	for (int i = 0; i < MAX_OBJECTS; i++) {
		if (list[i].key == key) {
			return &list[i];
		}
	}
	return nullptr;
}

// The marker: 16 bytes no shader of the engine uses, then the job number.
static const uint32_t MARKER[4] = { 0x46535231u, 0x9e3779b9u, 0x7f4a7c15u, 0xc2b2ae35u };
static thread_local VkCommandBuffer t_marked = VK_NULL_HANDLE;
static thread_local uint32_t t_job = 0;

static bool run_job(uint32_t job, VkCommandBuffer cmd);
static void device_lost_contexts(VkDevice device);

static VKAPI_ATTR void VKAPI_CALL layer_CmdPushConstants(VkCommandBuffer cmd, VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t offset, uint32_t size, const void *values) {
	Device *d = find(g_devices, key_of(cmd));
	if (size >= 20 && offset == 0 && memcmp(values, MARKER, sizeof(MARKER)) == 0) {
		t_marked = cmd;
		t_job = ((const uint32_t *)values)[4];
	} else if (t_marked == cmd) {
		t_marked = VK_NULL_HANDLE;
	}
	d->push_constants(cmd, layout, stages, offset, size, values);
}

static VKAPI_ATTR void VKAPI_CALL layer_CmdDispatch(VkCommandBuffer cmd, uint32_t x, uint32_t y, uint32_t z) {
	if (t_marked == cmd && cmd != VK_NULL_HANDLE) {
		t_marked = VK_NULL_HANDLE;
		if (run_job(t_job, cmd)) {
			return;
		}
		// Refused: the marker's own shader is a plain upscale, let it run.
	}
	find(g_devices, key_of(cmd))->dispatch(cmd, x, y, z);
}

static VkLayerInstanceCreateInfo *link_info(const VkInstanceCreateInfo *info) {
	for (const VkBaseInStructure *s = (const VkBaseInStructure *)info->pNext; s; s = s->pNext) {
		if (s->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && ((const VkLayerInstanceCreateInfo *)s)->function == VK_LAYER_LINK_INFO) {
			return (VkLayerInstanceCreateInfo *)s;
		}
	}
	return nullptr;
}

static VkLayerDeviceCreateInfo *link_info(const VkDeviceCreateInfo *info) {
	for (const VkBaseInStructure *s = (const VkBaseInStructure *)info->pNext; s; s = s->pNext) {
		if (s->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && ((const VkLayerDeviceCreateInfo *)s)->function == VK_LAYER_LINK_INFO) {
			return (VkLayerDeviceCreateInfo *)s;
		}
	}
	return nullptr;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateInstance(const VkInstanceCreateInfo *info, const VkAllocationCallbacks *alloc, VkInstance *out) {
	VkLayerInstanceCreateInfo *link = link_info(info);
	if (!link || !link->u.pLayerInfo) {
		return VK_ERROR_INITIALIZATION_FAILED;
	}
	PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
	link->u.pLayerInfo = link->u.pLayerInfo->pNext;
	PFN_vkCreateInstance next = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
	if (!next) {
		return VK_ERROR_INITIALIZATION_FAILED;
	}
	VkResult r = next(info, alloc, out);
	if (r != VK_SUCCESS) {
		return r;
	}
	AcquireSRWLockExclusive(&g_lock);
	Instance *slot = find(g_instances, (void *)nullptr);
	if (slot) {
		slot->handle = *out;
		slot->gipa = gipa;
		slot->destroy = (PFN_vkDestroyInstance)gipa(*out, "vkDestroyInstance");
		slot->key = key_of(*out);
	}
	ReleaseSRWLockExclusive(&g_lock);
	return slot ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED;
}

static VKAPI_ATTR void VKAPI_CALL layer_DestroyInstance(VkInstance instance, const VkAllocationCallbacks *alloc) {
	if (!instance) {
		return;
	}
	Instance *i = find(g_instances, key_of(instance));
	PFN_vkDestroyInstance destroy = i ? i->destroy : nullptr;
	if (i) {
		AcquireSRWLockExclusive(&g_lock);
		*i = {};
		ReleaseSRWLockExclusive(&g_lock);
	}
	if (destroy) {
		destroy(instance, alloc);
	}
}

// --- device features ---

// One feature struct the FSR shaders may need: the extension that brings it
// (nullptr = core in Vulkan 1.2) and how many VkBool32 follow the header.
// FSR 3.1 needs only the compute shader derivatives (checked with the
// validation layer), so that is all other makers' cards are asked for.
struct FeatureBlock {
	VkStructureType type;
	const char *extension;
	uint32_t flags; // number of VkBool32 members
};

static const VkStructureType FSR3_FEATURE = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR;
static const FeatureBlock FEATURES[] = {
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_EXTENDED_TYPES_FEATURES, nullptr, 1 },
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES, nullptr, 3 },
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VARIABLE_POINTERS_FEATURES, nullptr, 2 },
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES, nullptr, 1 },
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES, nullptr, 20 },
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES, VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME, 2 },
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, 1 },
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES, VK_KHR_MAINTENANCE_4_EXTENSION_NAME, 1 },
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES, VK_KHR_SHADER_INTEGER_DOT_PRODUCT_EXTENSION_NAME, 1 },
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES, VK_EXT_SHADER_DEMOTE_TO_HELPER_INVOCATION_EXTENSION_NAME, 1 },
	{ FSR3_FEATURE, VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME, 2 },
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME, 2 },
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_2_FEATURES_NV, VK_NV_COOPERATIVE_MATRIX_2_EXTENSION_NAME, 7 },
	{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT, VK_EXT_SHADER_FLOAT8_EXTENSION_NAME, 2 },
};
// Deliberately not VK_AMD_device_coherent_memory, though AMD's sample asks for
// it: with it on, the library puts all its images and buffers into the card's
// uncached memory (its search takes the last matching memory type) and FSR 4
// takes 3.5 ms instead of 1.7 ms (4K output, RX 9070 XT).
static const int FEATURE_COUNT = sizeof(FEATURES) / sizeof(FEATURES[0]);
// Extensions without a feature struct.
static const char *const PLAIN_EXTENSIONS[] = { VK_AMD_BUFFER_MARKER_EXTENSION_NAME };

static const uint32_t VENDOR_AMD = 0x1002;

struct FeatureStorage {
	VkStructureType sType;
	void *pNext;
	VkBool32 flags[24];
};

static VkResult create_extended(const Instance *inst, PFN_vkCreateDevice next, VkPhysicalDevice physical, const VkDeviceCreateInfo *info, const VkAllocationCallbacks *alloc, VkDevice *out, int *level) {
	PFN_vkEnumerateDeviceExtensionProperties enumerate = (PFN_vkEnumerateDeviceExtensionProperties)inst->gipa(inst->handle, "vkEnumerateDeviceExtensionProperties");
	PFN_vkGetPhysicalDeviceFeatures2 get_features = (PFN_vkGetPhysicalDeviceFeatures2)inst->gipa(inst->handle, "vkGetPhysicalDeviceFeatures2");
	PFN_vkGetPhysicalDeviceProperties get_properties = (PFN_vkGetPhysicalDeviceProperties)inst->gipa(inst->handle, "vkGetPhysicalDeviceProperties");
	if (!enumerate || !get_features || !get_properties) {
		return VK_ERROR_FEATURE_NOT_PRESENT;
	}
	VkPhysicalDeviceProperties props;
	get_properties(physical, &props);
	report("device %s, vendor 0x%04x, driver 0x%08x, Vulkan %u.%u\n", props.deviceName, props.vendorID, props.driverVersion, VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion));
	if (props.apiVersion < VK_API_VERSION_1_2) {
		return VK_ERROR_FEATURE_NOT_PRESENT;
	}
	const bool amd = props.vendorID == VENDOR_AMD; // only those can get FSR 4
	uint32_t count = 0;
	if (enumerate(physical, nullptr, &count, nullptr) != VK_SUCCESS || count == 0) {
		return VK_ERROR_FEATURE_NOT_PRESENT;
	}
	VkExtensionProperties *have = (VkExtensionProperties *)HeapAlloc(GetProcessHeap(), 0, sizeof(VkExtensionProperties) * count);
	const char **names = (const char **)HeapAlloc(GetProcessHeap(), 0, sizeof(char *) * (info->enabledExtensionCount + 32));
	if (!have || !names) {
		return VK_ERROR_OUT_OF_HOST_MEMORY;
	}
	enumerate(physical, nullptr, &count, have);
	uint32_t name_count = 0;
	for (uint32_t i = 0; i < info->enabledExtensionCount; i++) {
		names[name_count++] = info->ppEnabledExtensionNames[i];
	}
	auto supported = [&](const char *name) {
		for (uint32_t i = 0; i < count; i++) {
			if (strcmp(have[i].extensionName, name) == 0) {
				return true;
			}
		}
		return false;
	};
	auto add_name = [&](const char *name) {
		for (uint32_t i = 0; i < name_count; i++) {
			if (strcmp(names[i], name) == 0) {
				return;
			}
		}
		names[name_count++] = name;
		report("+ %s\n", name);
	};
	auto in_chain = [&](VkStructureType type) {
		for (const VkBaseInStructure *s = (const VkBaseInStructure *)info->pNext; s; s = s->pNext) {
			if (s->sType == type) {
				return true;
			}
		}
		return false;
	};
	// The per-version structs exclude the single ones; Godot does not use them.
	bool merged = in_chain(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) || in_chain(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES);

	// Ask what the card supports, then request exactly that.
	static FeatureStorage blocks[FEATURE_COUNT];
	VkPhysicalDeviceFeatures2 query = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
	bool use[FEATURE_COUNT] = {};
	void **tail = &query.pNext;
	for (int i = 0; i < FEATURE_COUNT; i++) {
		const FeatureBlock &f = FEATURES[i];
		use[i] = !merged && (amd || f.type == FSR3_FEATURE) && (!f.extension || supported(f.extension)) && !in_chain(f.type);
		if (use[i]) {
			blocks[i] = {};
			blocks[i].sType = f.type;
			*tail = &blocks[i];
			tail = &blocks[i].pNext;
		}
	}
	get_features(physical, &query);
	const void *chain = info->pNext;
	// Vulkan 1.1's features sit in one struct that Godot fills in itself, so the
	// two missing ones are switched on in there, for the time of this call.
	VkPhysicalDeviceVulkan11Features *v11 = nullptr;
	for (const VkBaseInStructure *s = (const VkBaseInStructure *)info->pNext; s; s = s->pNext) {
		if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES) {
			v11 = (VkPhysicalDeviceVulkan11Features *)s;
		}
	}
	VkPhysicalDeviceVulkan11Features v11_before = {};
	if (v11) {
		v11_before = *v11;
	}
	bool fsr3 = false;
	for (int i = FEATURE_COUNT - 1; i >= 0; i--) {
		if (!use[i]) {
			continue;
		}
		if (v11 && FEATURES[i].type == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VARIABLE_POINTERS_FEATURES) {
			v11->variablePointersStorageBuffer = blocks[i].flags[0];
			v11->variablePointers = blocks[i].flags[1];
			continue;
		}
		bool any = false;
		for (uint32_t k = 0; k < FEATURES[i].flags; k++) {
			any = any || blocks[i].flags[k];
		}
		if (!any) {
			continue; // the extension is there, what it brings is not
		}
		fsr3 = fsr3 || (FEATURES[i].type == FSR3_FEATURE && blocks[i].flags[1]); // linear groups
		if (FEATURES[i].type == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR) {
			blocks[i].flags[1] = VK_FALSE; // robust access costs time
		}
		if (FEATURES[i].type == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES) {
			// Only non-uniform indexing (3-6), partially bound sets (17) and
			// runtime arrays (19).
			for (int k = 0; k < 20; k++) {
				if (!((k >= 3 && k <= 6) || k == 17 || k == 19)) {
					blocks[i].flags[k] = VK_FALSE;
				}
			}
		}
		blocks[i].pNext = (void *)chain;
		chain = &blocks[i];
		if (FEATURES[i].extension) {
			add_name(FEATURES[i].extension);
		}
	}
	for (const char *name : PLAIN_EXTENSIONS) {
		if (amd && supported(name)) {
			add_name(name);
		}
	}
	VkDeviceCreateInfo patched = *info;
	VkPhysicalDeviceFeatures core = {};
	if (amd && info->pEnabledFeatures) {
		core = *info->pEnabledFeatures;
		core.shaderInt16 = query.features.shaderInt16;
		core.shaderInt64 = query.features.shaderInt64;
		core.shaderImageGatherExtended = query.features.shaderImageGatherExtended;
		core.shaderStorageImageReadWithoutFormat = query.features.shaderStorageImageReadWithoutFormat;
		core.shaderStorageImageWriteWithoutFormat = query.features.shaderStorageImageWriteWithoutFormat;
		core.shaderStorageImageExtendedFormats = query.features.shaderStorageImageExtendedFormats;
		patched.pEnabledFeatures = &core;
	}
	patched.pNext = chain;
	patched.enabledExtensionCount = name_count;
	patched.ppEnabledExtensionNames = names;
	*level = amd ? 2 : 1;
	VkResult r = amd || fsr3 ? next(physical, &patched, alloc, out) : VK_ERROR_FEATURE_NOT_PRESENT;
	if (v11) {
		*v11 = v11_before;
	}
	report("extended device: VkResult %d\n", (int)r);
	HeapFree(GetProcessHeap(), 0, have);
	HeapFree(GetProcessHeap(), 0, names);
	return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo *info, const VkAllocationCallbacks *alloc, VkDevice *out) {
	Instance *inst = find(g_instances, key_of(physical));
	VkLayerDeviceCreateInfo *link = link_info(info);
	if (!inst || !link || !link->u.pLayerInfo) {
		return VK_ERROR_INITIALIZATION_FAILED;
	}
	VkLayerDeviceLink *here = link->u.pLayerInfo;
	PFN_vkGetInstanceProcAddr gipa = here->pfnNextGetInstanceProcAddr;
	PFN_vkGetDeviceProcAddr gdpa = here->pfnNextGetDeviceProcAddr;
	PFN_vkCreateDevice next = (PFN_vkCreateDevice)gipa(inst->handle, "vkCreateDevice");
	if (!next) {
		return VK_ERROR_INITIALIZATION_FAILED;
	}
	link->u.pLayerInfo = here->pNext;
	int level = 0;
	VkResult r = create_extended(inst, next, physical, info, alloc, out, &level);
	if (r != VK_SUCCESS) {
		// Exactly what the engine asked for, so the game starts either way.
		level = 0;
		link->u.pLayerInfo = here->pNext;
		r = next(physical, info, alloc, out);
	}
	if (r != VK_SUCCESS) {
		return r;
	}
	AcquireSRWLockExclusive(&g_lock);
	Device *d = find(g_devices, (void *)nullptr);
	if (d) {
		d->handle = *out;
		d->physical = physical;
		d->gdpa = gdpa;
		d->destroy = (PFN_vkDestroyDevice)gdpa(*out, "vkDestroyDevice");
		d->dispatch = (PFN_vkCmdDispatch)gdpa(*out, "vkCmdDispatch");
		d->push_constants = (PFN_vkCmdPushConstants)gdpa(*out, "vkCmdPushConstants");
		d->level = level;
		d->key = key_of(*out);
	}
	ReleaseSRWLockExclusive(&g_lock);
	return d ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED;
}

static VKAPI_ATTR void VKAPI_CALL layer_DestroyDevice(VkDevice device, const VkAllocationCallbacks *alloc) {
	if (!device) {
		return;
	}
	device_lost_contexts(device);
	Device *d = find(g_devices, key_of(device));
	PFN_vkDestroyDevice destroy = d ? d->destroy : nullptr;
	if (d) {
		AcquireSRWLockExclusive(&g_lock);
		*d = {};
		ReleaseSRWLockExclusive(&g_lock);
	}
	if (destroy) {
		destroy(device, alloc);
	}
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL layer_GetDeviceProcAddr(VkDevice device, const char *name);
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL layer_GetInstanceProcAddr(VkInstance instance, const char *name);

struct Hook {
	const char *name;
	PFN_vkVoidFunction fn;
	bool device;
};
static const Hook HOOKS[] = {
	{ "vkGetInstanceProcAddr", (PFN_vkVoidFunction)layer_GetInstanceProcAddr, false },
	{ "vkCreateInstance", (PFN_vkVoidFunction)layer_CreateInstance, false },
	{ "vkDestroyInstance", (PFN_vkVoidFunction)layer_DestroyInstance, false },
	{ "vkCreateDevice", (PFN_vkVoidFunction)layer_CreateDevice, false },
	{ "vkGetDeviceProcAddr", (PFN_vkVoidFunction)layer_GetDeviceProcAddr, true },
	{ "vkDestroyDevice", (PFN_vkVoidFunction)layer_DestroyDevice, true },
	{ "vkCmdDispatch", (PFN_vkVoidFunction)layer_CmdDispatch, true },
	{ "vkCmdPushConstants", (PFN_vkVoidFunction)layer_CmdPushConstants, true },
};

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL layer_GetDeviceProcAddr(VkDevice device, const char *name) {
	for (const Hook &h : HOOKS) {
		if (h.device && strcmp(h.name, name) == 0) {
			return h.fn;
		}
	}
	Device *d = device ? find(g_devices, key_of(device)) : nullptr;
	return d ? d->gdpa(device, name) : nullptr;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL layer_GetInstanceProcAddr(VkInstance instance, const char *name) {
	for (const Hook &h : HOOKS) {
		if (strcmp(h.name, name) == 0) {
			return h.fn;
		}
	}
	Instance *i = instance ? find(g_instances, key_of(instance)) : nullptr;
	return i ? i->gipa(instance, name) : nullptr;
}

#pragma comment(linker, "/EXPORT:vkNegotiateLoaderLayerInterfaceVersion")
extern "C" VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *v) {
	if (!v || v->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT || v->loaderLayerInterfaceVersion < 2) {
		return VK_ERROR_INITIALIZATION_FAILED;
	}
	v->loaderLayerInterfaceVersion = 2;
	v->pfnGetInstanceProcAddr = layer_GetInstanceProcAddr;
	v->pfnGetDeviceProcAddr = layer_GetDeviceProcAddr;
	v->pfnGetPhysicalDeviceProcAddr = nullptr;
	return VK_SUCCESS;
}

// ---------------------------------------------------------------------------
// AMD FSR contexts
// ---------------------------------------------------------------------------

// One upscale as GDScript packs it (little endian, see _upscale_view in fsr_upscaler.gd).
#pragma pack(push, 4)
struct Job {
	uint64_t images[5]; // colour, depth, motion, reactive, output (VkImage)
	uint32_t formats[5]; // VkFormat of each
	uint32_t render_w, render_h;
	uint32_t output_w, output_h;
	float jitter_x, jitter_y;
	float motion_x, motion_y;
	float delta_ms;
	float sharpness; // 0 = no sharpening pass
	float z_near, z_far, fov_y;
	float pre_exposure;
	uint32_t reset;
};
struct ContextRequest {
	uint64_t device; // VkDevice as Godot reports it
	uint64_t physical;
	uint64_t version; // provider to force, 0 = let FSR choose
	uint32_t render_w, render_h;
	uint32_t output_w, output_h;
	uint32_t flags; // FfxApiCreateContextUpscaleFlags
};
#pragma pack(pop)

struct Context {
	ffxContext ffx;
	VkDevice device;
	int retire; // ticks left before it is destroyed, 0 = in use
	uint64_t version_id;
	char version[64];
	uint64_t memory;
	bool used;
};

static const int MAX_CONTEXTS = 16;
static const int JOB_SLOTS = 32;
static const int RETIRE_TICKS = 8;
static Context g_contexts[MAX_CONTEXTS];
static struct {
	Job job;
	int context;
	uint32_t id;
} g_jobs[JOB_SLOTS];
static uint32_t g_next_job = 1;
static SRWLOCK g_ffx_lock = SRWLOCK_INIT;

static HMODULE g_ffx_module = nullptr;
static ffxFunctions g_ffx = {};
static volatile LONG g_dispatched = 0;
static volatile LONG g_failed = 0; // last failing return code of a dispatch, 0 = none
static volatile LONG g_creating = 0; // contexts being made right now (worker threads)
static volatile LONG g_guard_from = 0; // g_dispatched when the last one was ready
static volatile LONG g_guard_ticks = 0; // frames since then
static bool g_crashed = false; // an AMD call raised an exception: never call it again

static void ffx_message(uint32_t type, const wchar_t *text) {
	char utf8[400];
	if (WideCharToMultiByte(CP_UTF8, 0, text, -1, utf8, sizeof(utf8), nullptr, nullptr) > 0) {
		report("%s: %s\n", type == FFX_API_MESSAGE_TYPE_ERROR ? "FSR error" : "FSR warning", utf8);
	}
}

static int on_exception(DWORD code) {
	g_crashed = true;
	set_error("exception 0x%08lx inside the FSR library", code);
	return EXCEPTION_EXECUTE_HANDLER;
}

// The AMD calls, each guarded: an access violation in there must not take the
// game down.
static ffxReturnCode_t safe_create(ffxContext *ctx, ffxCreateContextDescHeader *desc) {
	__try {
		return g_ffx.CreateContext(ctx, desc, nullptr);
	} __except (on_exception(GetExceptionCode())) {
		return FFX_API_RETURN_ERROR;
	}
}
static ffxReturnCode_t safe_destroy(ffxContext *ctx) {
	__try {
		return g_ffx.DestroyContext(ctx, nullptr);
	} __except (on_exception(GetExceptionCode())) {
		return FFX_API_RETURN_ERROR;
	}
}
static ffxReturnCode_t safe_query(ffxContext *ctx, ffxQueryDescHeader *desc) {
	__try {
		return g_ffx.Query(ctx, desc);
	} __except (on_exception(GetExceptionCode())) {
		return FFX_API_RETURN_ERROR;
	}
}
static ffxReturnCode_t safe_configure(ffxContext *ctx, const ffxConfigureDescHeader *desc) {
	__try {
		return g_ffx.Configure(ctx, desc);
	} __except (on_exception(GetExceptionCode())) {
		return FFX_API_RETURN_ERROR;
	}
}
static ffxReturnCode_t safe_dispatch(ffxContext *ctx, const ffxDispatchDescHeader *desc) {
	__try {
		return g_ffx.Dispatch(ctx, desc);
	} __except (on_exception(GetExceptionCode())) {
		return FFX_API_RETURN_ERROR;
	}
}

static bool ffx_open() {
	if (g_crashed) {
		return false;
	}
	if (g_ffx_module) {
		return true;
	}
	wchar_t path[MAX_PATH];
	swprintf_s(path, L"%samd_fidelityfx_loader_vk.dll", g_dir);
	HMODULE m = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
	if (!m) {
		set_error("amd_fidelityfx_loader_vk.dll not loaded (Windows error %lu)", GetLastError());
		return false;
	}
	g_ffx.CreateContext = (PfnFfxCreateContext)GetProcAddress(m, "ffxCreateContext");
	g_ffx.DestroyContext = (PfnFfxDestroyContext)GetProcAddress(m, "ffxDestroyContext");
	g_ffx.Configure = (PfnFfxConfigure)GetProcAddress(m, "ffxConfigure");
	g_ffx.Query = (PfnFfxQuery)GetProcAddress(m, "ffxQuery");
	g_ffx.Dispatch = (PfnFfxDispatch)GetProcAddress(m, "ffxDispatch");
	if (!g_ffx.CreateContext || !g_ffx.DestroyContext || !g_ffx.Query || !g_ffx.Dispatch) {
		set_error("amd_fidelityfx_loader_vk.dll lacks the FSR functions");
		FreeLibrary(m);
		return false;
	}
	g_ffx_module = m;
	return true;
}

static PFN_vkGetDeviceProcAddr loader_gdpa() {
	HMODULE vk = GetModuleHandleW(L"vulkan-1.dll");
	return vk ? (PFN_vkGetDeviceProcAddr)GetProcAddress(vk, "vkGetDeviceProcAddr") : nullptr;
}

// 0 = no layer or a device without FSR's features, 1 = FSR 3.1 can run, 2 = all.
static int layer_state(VkDevice device) {
	Device *d = device ? find(g_devices, key_of(device)) : nullptr;
	return d ? d->level : 0;
}

static int64_t context_create(const ContextRequest &rq) {
	VkDevice device = (VkDevice)rq.device;
	const int state = layer_state(device);
	if (state == 0) {
		set_error("no Vulkan layer or no features for FSR on this device");
		return -1;
	}
	if (state == 1 && !rq.version) {
		set_error("this device needs an explicit version (see versions)");
		return -1;
	}
	if (!ffx_open()) {
		return -2;
	}
	ffxCreateBackendVKDesc backend = {};
	backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
	backend.deviceContext.vkDevice = device;
	backend.deviceContext.vkPhysicalDevice = (VkPhysicalDevice)rq.physical;
	backend.deviceContext.vkDeviceProcAddr = loader_gdpa();
	ffxCreateContextDescUpscaleVersion api = {};
	api.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
	api.header.pNext = &backend.header;
	api.version = FFX_UPSCALER_VERSION;
	ffxOverrideVersion force = {};
	force.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
	force.header.pNext = &api.header;
	force.versionId = rq.version;
	ffxCreateContextDescUpscale desc = {};
	desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
	desc.header.pNext = rq.version ? &force.header : &api.header;
	desc.flags = rq.flags;
	desc.maxRenderSize = { rq.render_w, rq.render_h };
	desc.maxUpscaleSize = { rq.output_w, rq.output_h };
	desc.fpMessage = ffx_message;

	InterlockedIncrement(&g_creating);
	guard_write(PHASE_CONTEXT);
	ffxContext ffx = nullptr;
	ffxReturnCode_t r = safe_create(&ffx, &desc.header);
	g_guard_from = g_dispatched;
	g_guard_ticks = 0;
	InterlockedDecrement(&g_creating);
	if (r != FFX_API_RETURN_OK || !ffx) {
		if (!g_crashed) {
			set_error("ffxCreateContext returned %u", r);
			guard_write(PHASE_IDLE);
		}
		return -3;
	}
	Context c = {};
	c.ffx = ffx;
	c.device = device;
	c.used = true;
	ffxQueryGetProviderVersion version = {};
	version.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
	if (safe_query(&ffx, &version.header) == FFX_API_RETURN_OK && version.versionName) {
		c.version_id = version.versionId;
		strncpy_s(c.version, version.versionName, _TRUNCATE);
	}
	FfxApiEffectMemoryUsage memory = {};
	ffxQueryDescUpscaleGetGPUMemoryUsage usage = {};
	usage.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GPU_MEMORY_USAGE;
	usage.gpuMemoryUsageUpscaler = &memory;
	if (safe_query(&ffx, &usage.header) == FFX_API_RETURN_OK) {
		c.memory = memory.totalUsageInBytes;
	}
	int64_t handle = -4;
	AcquireSRWLockExclusive(&g_ffx_lock);
	for (int i = 0; i < MAX_CONTEXTS; i++) {
		if (!g_contexts[i].used) {
			g_contexts[i] = c;
			handle = i + 1;
			break;
		}
	}
	ReleaseSRWLockExclusive(&g_ffx_lock);
	if (handle < 0) {
		set_error("too many FSR contexts");
		safe_destroy(&ffx);
	}
	return handle;
}

static Context *context_at(int64_t handle) {
	if (handle < 1 || handle > MAX_CONTEXTS || !g_contexts[handle - 1].used) {
		return nullptr;
	}
	return &g_contexts[handle - 1];
}

// One of FSR 3.1's own constants (FSR 4 has none and refuses).
static int64_t context_tune(int64_t handle, int64_t key, float value) {
	int64_t taken = 0;
	AcquireSRWLockExclusive(&g_ffx_lock);
	Context *c = context_at(handle);
	if (c && c->retire == 0 && !g_crashed && g_ffx.Configure) {
		ffxConfigureDescUpscaleKeyValue desc = {};
		desc.header.type = FFX_API_CONFIGURE_DESC_TYPE_UPSCALE_KEYVALUE;
		desc.key = (uint64_t)key;
		desc.ptr = &value;
		taken = safe_configure(&c->ffx, &desc.header) == FFX_API_RETURN_OK;
	}
	ReleaseSRWLockExclusive(&g_ffx_lock);
	return taken;
}

// The GPU may still work on the last frames: destroyed a few ticks later.
static void context_retire(int64_t handle) {
	AcquireSRWLockExclusive(&g_ffx_lock);
	Context *c = context_at(handle);
	if (c && c->retire == 0) {
		c->retire = RETIRE_TICKS;
	}
	ReleaseSRWLockExclusive(&g_ffx_lock);
}

static void context_free(Context *c) {
	if (!g_crashed) {
		safe_destroy(&c->ffx);
	}
	*c = {};
}

// Once per drawn frame.
static void tick() {
	AcquireSRWLockExclusive(&g_ffx_lock);
	for (Context &c : g_contexts) {
		if (c.used && c.retire > 0 && --c.retire == 0) {
			context_free(&c);
		}
	}
	ReleaseSRWLockExclusive(&g_ffx_lock);
	// The risky part ends with 30 good frames, or after a while without any
	// (the window is minimised, the context was not needed after all).
	if (g_guard_phase == PHASE_CONTEXT && g_creating == 0 && !g_crashed && (g_dispatched - g_guard_from >= 30 || ++g_guard_ticks >= 300)) {
		guard_write(PHASE_IDLE);
	}
}

// The device goes (or, with VK_NULL_HANDLE, the program ends): whatever is left
// goes first. Meant to run before vkDestroyDevice; inside it AMD's library
// may raise an exception, which is caught and changes nothing any more.
static void device_lost_contexts(VkDevice device) {
	if (g_guard_phase == PHASE_CONTEXT && !g_crashed) {
		guard_write(PHASE_IDLE); // a clean quit before 30 frames
	}
	AcquireSRWLockExclusive(&g_ffx_lock);
	for (Context &c : g_contexts) {
		if (c.used && (device == VK_NULL_HANDLE || c.device == device)) {
			Device *d = find(g_devices, key_of(c.device));
			PFN_vkDeviceWaitIdle wait = d ? (PFN_vkDeviceWaitIdle)d->gdpa(c.device, "vkDeviceWaitIdle") : nullptr;
			if (wait) {
				wait(c.device);
			}
			context_free(&c);
		}
	}
	ReleaseSRWLockExclusive(&g_ffx_lock);
}

static int64_t queue_job(int64_t handle, const Job &job) {
	AcquireSRWLockExclusive(&g_ffx_lock);
	int64_t id = 0;
	Context *c = context_at(handle);
	if (c && c->retire == 0 && !g_crashed) {
		id = g_next_job++;
		if (g_next_job == 0) {
			g_next_job = 1;
		}
		auto &slot = g_jobs[id % JOB_SLOTS];
		slot.job = job;
		slot.context = (int)handle;
		slot.id = (uint32_t)id;
	}
	ReleaseSRWLockExclusive(&g_ffx_lock);
	return id;
}

static FfxApiResource image_resource(const Job &j, int index, uint32_t w, uint32_t h, bool output) {
	FfxApiResource r = {};
	if (!j.images[index]) {
		return r;
	}
	r.resource = (void *)j.images[index];
	r.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
	r.description.format = ffxApiGetSurfaceFormatVK((VkFormat)j.formats[index]);
	r.description.width = w;
	r.description.height = h;
	r.description.depth = 1;
	r.description.mipCount = 1;
	r.description.usage = output ? FFX_API_RESOURCE_USAGE_UAV : FFX_API_RESOURCE_USAGE_READ_ONLY;
	// The layouts Godot's marker dispatch leaves: sampled textures are
	// SHADER_READ_ONLY_OPTIMAL, storage images GENERAL.
	r.state = output ? FFX_API_RESOURCE_STATE_UNORDERED_ACCESS : FFX_API_RESOURCE_STATE_COMPUTE_READ;
	return r;
}

// Runs where Godot recorded the marker dispatch. False = nothing was recorded,
// the dispatch may go ahead (after a failing ffxDispatch it may not: the bound
// pipeline is AMD's by then).
static bool run_job(uint32_t id, VkCommandBuffer cmd) {
	bool recorded = false;
	AcquireSRWLockExclusive(&g_ffx_lock);
	auto &slot = g_jobs[id % JOB_SLOTS];
	Context *c = slot.id == id ? context_at(slot.context) : nullptr;
	if (c && !g_crashed) {
		recorded = true;
		const Job &j = slot.job;
		ffxDispatchDescUpscale d = {};
		d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
		d.commandList = cmd;
		d.color = image_resource(j, 0, j.render_w, j.render_h, false);
		d.depth = image_resource(j, 1, j.render_w, j.render_h, false);
		d.motionVectors = image_resource(j, 2, j.render_w, j.render_h, false);
		d.reactive = image_resource(j, 3, j.render_w, j.render_h, false);
		d.output = image_resource(j, 4, j.output_w, j.output_h, true);
		d.jitterOffset = { j.jitter_x, j.jitter_y };
		d.motionVectorScale = { j.motion_x, j.motion_y };
		d.renderSize = { j.render_w, j.render_h };
		d.upscaleSize = { j.output_w, j.output_h };
		d.enableSharpening = j.sharpness > 0.0f;
		d.sharpness = j.sharpness;
		d.frameTimeDelta = j.delta_ms;
		d.preExposure = j.pre_exposure;
		d.reset = j.reset != 0;
		d.cameraNear = j.z_near;
		d.cameraFar = j.z_far;
		d.cameraFovAngleVertical = j.fov_y;
		d.viewSpaceToMetersFactor = 1.0f;
		ffxReturnCode_t r = safe_dispatch(&c->ffx, &d.header);
		if (r == FFX_API_RETURN_OK) {
			InterlockedIncrement(&g_dispatched);
		} else {
			if (!g_crashed) {
				set_error("ffxDispatch returned %u", r);
			}
			InterlockedExchange(&g_failed, r ? (LONG)r : 1);
		}
	}
	slot.id = 0;
	ReleaseSRWLockExclusive(&g_ffx_lock);
	return recorded;
}

// "id name" per line of every upscaler version this device can run.
static void list_versions(VkDevice device, VkPhysicalDevice physical, char *out, size_t size) {
	out[0] = 0;
	const int state = layer_state(device);
	if (state == 0 || !ffx_open()) {
		return;
	}
	VkDeviceContext dc = { device, physical, loader_gdpa() };
	uint64_t count = 16;
	uint64_t ids[16] = {};
	const char *names[16] = {};
	ffxQueryDescGetVersions q = {};
	q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
	q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
	q.device = &dc;
	q.outputCount = &count;
	q.versionIds = ids;
	q.versionNames = names;
	if (safe_query(nullptr, &q.header) != FFX_API_RETURN_OK) {
		return;
	}
	size_t n = 0;
	for (uint64_t i = 0; i < count && i < 16; i++) {
		if (state == 1 && names[i] && atoi(names[i]) >= 4) {
			continue; // whatever the library says: its features are not switched on
		}
		n += (size_t)_snprintf_s(out + n, size - n, _TRUNCATE, "%lld %s\n", (long long)ids[i], names[i] ? names[i] : "?");
	}
}

// ---------------------------------------------------------------------------
// GDExtension: class FsrNative (static methods)
// ---------------------------------------------------------------------------

static GDExtensionClassLibraryPtr g_library = nullptr;
static struct {
	GDExtensionInterfaceStringNameNewWithLatin1Chars string_name_new;
	GDExtensionInterfaceStringNewWithUtf8Chars string_new;
	GDExtensionInterfacePackedByteArrayOperatorIndexConst bytes_at;
	GDExtensionInterfaceClassdbRegisterExtensionClass5 register_class;
	GDExtensionInterfaceClassdbRegisterExtensionClassMethod register_method;
	GDExtensionInterfaceClassdbUnregisterExtensionClass unregister_class;
	GDExtensionInterfaceClassdbConstructObject2 construct;
	GDExtensionInterfaceObjectSetInstance set_instance;
	GDExtensionVariantFromTypeConstructorFunc variant_from_int;
	GDExtensionVariantFromTypeConstructorFunc variant_from_string;
	GDExtensionTypeFromVariantConstructorFunc int_from_variant;
	GDExtensionTypeFromVariantConstructorFunc bytes_from_variant;
	GDExtensionPtrDestructor string_free;
	GDExtensionPtrDestructor bytes_free;
} gd;

// Engine value types this file touches: opaque storage of the right size
// (extension_api.json, 64-bit builds: String/StringName 8, Packed*Array 16).
struct GdString { alignas(8) uint8_t data[8]; };
struct GdBytes { alignas(8) uint8_t data[16]; };

static char g_text[4096];

enum Method {
	M_STATE, // (device) -> see layer_state
	M_GUARD, // () -> 0, or the phase in which the last run died
	M_GUARD_RESET, // ()
	M_CREATE, // (ContextRequest bytes) -> handle or a negative error
	M_RETIRE, // (handle)
	M_TUNE, // (handle, FfxApiConfigureUpscaleKey, value in thousandths) -> 1 = taken
	M_QUEUE, // (handle, Job bytes) -> job number for the marker, 0 = refused
	M_TICK, // ()
	M_DISPATCHED, // () -> number of upscales so far
	M_FAILED, // () -> last error code of a dispatch, 0 = none
	M_MEMORY, // (handle) -> bytes
	M_VERSION, // (handle) -> name of the FSR version that runs
	M_VERSIONS, // (device, physical) -> lines "id name"
	M_ERROR, // () -> text
	M_REPORT, // () -> text
	M_COUNT,
};

struct MethodInfo {
	const char *name;
	const char *args; // i = int, b = PackedByteArray
	char ret; // i = int, s = String, v = nothing
};
static const MethodInfo METHODS[M_COUNT] = {
	{ "layer_state", "i", 'i' },
	{ "guard_state", "", 'i' },
	{ "guard_reset", "", 'v' },
	{ "create_context", "b", 'i' },
	{ "retire_context", "i", 'v' },
	{ "tune_context", "iii", 'i' },
	{ "queue_upscale", "ib", 'i' },
	{ "tick", "", 'v' },
	{ "dispatched", "", 'i' },
	{ "failed", "", 'i' },
	{ "context_memory", "i", 'i' },
	{ "context_version", "i", 's' },
	{ "versions", "ii", 's' },
	{ "last_error", "", 's' },
	{ "report", "", 's' },
};

// ints: the integer arguments in order; bytes: the byte array argument.
static int64_t run_method(int m, const int64_t *ints, GDExtensionConstTypePtr bytes, const char **text) {
	*text = "";
	switch (m) {
		case M_STATE:
			return layer_state((VkDevice)ints[0]);
		case M_GUARD:
			return g_guard_off;
		case M_GUARD_RESET:
			g_guard_off = 0;
			guard_write(g_guard_phase);
			return 0;
		case M_CREATE: {
			const void *last = bytes ? gd.bytes_at(bytes, sizeof(ContextRequest) - 1) : nullptr;
			if (!last) {
				set_error("create_context: wrong data size");
				return -10;
			}
			ContextRequest rq;
			memcpy(&rq, gd.bytes_at(bytes, 0), sizeof(rq));
			return context_create(rq);
		}
		case M_RETIRE:
			context_retire(ints[0]);
			return 0;
		case M_TUNE:
			return context_tune(ints[0], ints[1], (float)ints[2] / 1000.0f);
		case M_QUEUE: {
			const void *last = bytes ? gd.bytes_at(bytes, sizeof(Job) - 1) : nullptr;
			if (!last) {
				set_error("queue_upscale: wrong data size");
				return 0;
			}
			Job job;
			memcpy(&job, gd.bytes_at(bytes, 0), sizeof(job));
			return queue_job(ints[0], job);
		}
		case M_TICK:
			tick();
			return 0;
		case M_DISPATCHED:
			return g_dispatched;
		case M_FAILED:
			return g_failed;
		case M_MEMORY: {
			Context *c = context_at(ints[0]);
			return c ? (int64_t)c->memory : 0;
		}
		case M_VERSION: {
			Context *c = context_at(ints[0]);
			*text = c ? c->version : "";
			return 0;
		}
		case M_VERSIONS:
			list_versions((VkDevice)ints[0], (VkPhysicalDevice)ints[1], g_text, sizeof(g_text));
			*text = g_text;
			return 0;
		case M_ERROR:
			*text = g_error;
			return 0;
		case M_REPORT:
			*text = g_report;
			return 0;
	}
	return 0;
}

static void method_call(void *userdata, GDExtensionClassInstancePtr, const GDExtensionConstVariantPtr *args, GDExtensionInt count, GDExtensionVariantPtr ret, GDExtensionCallError *error) {
	const int m = (int)(intptr_t)userdata;
	const MethodInfo &info = METHODS[m];
	const int want = (int)strlen(info.args);
	if (count != want) {
		error->error = count < want ? GDEXTENSION_CALL_ERROR_TOO_FEW_ARGUMENTS : GDEXTENSION_CALL_ERROR_TOO_MANY_ARGUMENTS;
		error->expected = want;
		return;
	}
	int64_t ints[4] = {};
	int n = 0;
	GdBytes bytes = {};
	bool has_bytes = false;
	for (int i = 0; i < want; i++) {
		if (info.args[i] == 'b') {
			gd.bytes_from_variant(&bytes, (GDExtensionVariantPtr)args[i]);
			has_bytes = true;
		} else {
			gd.int_from_variant(&ints[n++], (GDExtensionVariantPtr)args[i]);
		}
	}
	const char *text = "";
	int64_t value = run_method(m, ints, has_bytes ? &bytes : nullptr, &text);
	if (has_bytes) {
		gd.bytes_free(&bytes);
	}
	if (info.ret == 'i') {
		gd.variant_from_int(ret, &value);
	} else if (info.ret == 's') {
		GdString s;
		gd.string_new(&s, text);
		gd.variant_from_string(ret, &s);
		gd.string_free(&s);
	}
}

static void method_ptrcall(void *userdata, GDExtensionClassInstancePtr, const GDExtensionConstTypePtr *args, GDExtensionTypePtr ret) {
	const int m = (int)(intptr_t)userdata;
	const MethodInfo &info = METHODS[m];
	int64_t ints[4] = {};
	int n = 0;
	GDExtensionConstTypePtr bytes = nullptr;
	for (int i = 0; info.args[i]; i++) {
		if (info.args[i] == 'b') {
			bytes = args[i];
		} else {
			ints[n++] = *(const int64_t *)args[i];
		}
	}
	const char *text = "";
	int64_t value = run_method(m, ints, bytes, &text);
	if (info.ret == 'i') {
		*(int64_t *)ret = value;
	} else if (info.ret == 's') {
		gd.string_free(ret);
		gd.string_new(ret, text);
	}
}

static GDExtensionObjectPtr create_instance(void *, GDExtensionBool) {
	GdString parent, self;
	gd.string_name_new(&parent, "RefCounted", true);
	gd.string_name_new(&self, "FsrNative", true);
	GDExtensionObjectPtr obj = gd.construct(&parent);
	gd.set_instance(obj, &self, (GDExtensionClassInstancePtr)1); // no state of its own
	return obj;
}
static void free_instance(void *, GDExtensionClassInstancePtr) {}

static void register_classes() {
	GdString cls, parent, empty_name, hint;
	gd.string_name_new(&cls, "FsrNative", true);
	gd.string_name_new(&parent, "RefCounted", true);
	gd.string_name_new(&empty_name, "", true);
	gd.string_new(&hint, "");
	GDExtensionClassCreationInfo5 info = {};
	// Internal, so not in the editor's documentation. An exposed class also makes
	// Godot 4.7.2 crash at the end of a project's very first import (any addon's
	// class does: the editor writes its documentation after it was cleaned up).
	info.is_exposed = false;
	info.create_instance_func = create_instance;
	info.free_instance_func = free_instance;
	gd.register_class(g_library, &cls, &parent, &info);
	for (int m = 0; m < M_COUNT; m++) {
		const MethodInfo &src = METHODS[m];
		GdString name, arg_names[4];
		GDExtensionPropertyInfo args[4] = {};
		GDExtensionClassMethodArgumentMetadata meta[4] = {};
		gd.string_name_new(&name, src.name, true);
		uint32_t n = 0;
		for (; src.args[n]; n++) {
			static const char *const NAMES[4] = { "a", "b", "c", "d" };
			gd.string_name_new(&arg_names[n], NAMES[n], true);
			args[n].type = src.args[n] == 'b' ? GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY : GDEXTENSION_VARIANT_TYPE_INT;
			args[n].name = &arg_names[n];
			args[n].class_name = &empty_name;
			args[n].hint_string = &hint;
			args[n].usage = 6;
		}
		GDExtensionPropertyInfo ret = {};
		ret.type = src.ret == 's' ? GDEXTENSION_VARIANT_TYPE_STRING : GDEXTENSION_VARIANT_TYPE_INT;
		ret.name = &empty_name;
		ret.class_name = &empty_name;
		ret.hint_string = &hint;
		ret.usage = 6;
		GDExtensionClassMethodInfo mi = {};
		mi.name = &name;
		mi.method_userdata = (void *)(intptr_t)m;
		mi.call_func = method_call;
		mi.ptrcall_func = method_ptrcall;
		mi.method_flags = GDEXTENSION_METHOD_FLAG_NORMAL | GDEXTENSION_METHOD_FLAG_STATIC;
		mi.has_return_value = src.ret != 'v';
		mi.return_value_info = &ret;
		mi.argument_count = n;
		mi.arguments_info = args;
		mi.arguments_metadata = meta;
		gd.register_method(g_library, &cls, &mi);
	}
	gd.string_free(&hint);
}

// --- activation of the layer ---

static wchar_t *g_old_path = nullptr;
static wchar_t *g_old_layers = nullptr;
static bool g_env_set = false;

static wchar_t *env_append(const wchar_t *name, const wchar_t *value) {
	DWORD n = GetEnvironmentVariableW(name, nullptr, 0);
	wchar_t *old = nullptr;
	if (n > 0) {
		old = (wchar_t *)HeapAlloc(GetProcessHeap(), 0, n * sizeof(wchar_t));
		GetEnvironmentVariableW(name, old, n);
	}
	size_t len = (old ? wcslen(old) + 1 : 0) + wcslen(value) + 1;
	wchar_t *all = (wchar_t *)HeapAlloc(GetProcessHeap(), 0, len * sizeof(wchar_t));
	all[0] = 0;
	if (old && old[0]) {
		wcscat_s(all, len, old);
		wcscat_s(all, len, L";");
	}
	wcscat_s(all, len, value);
	SetEnvironmentVariableW(name, all);
	HeapFree(GetProcessHeap(), 0, all);
	return old;
}

static bool command_line_has(const wchar_t *what) {
	return wcsstr(GetCommandLineW(), what) != nullptr;
}

static void layer_enable() {
	// No window, no upscaling: servers, exports, imports, tests.
	if (command_line_has(L"--headless") || command_line_has(L"--no-fsr-layer") || GetEnvironmentVariableW(L"FSR_UPSCALER_OFF", nullptr, 0) > 0) {
		report("not enabled for this start\n");
		return;
	}
	if (guard_find_path()) {
		guard_read();
	}
	if (g_guard_off) {
		guard_write(PHASE_IDLE);
		report("off: the last start stopped in phase %d\n", g_guard_off);
		return;
	}
	if (!g_dir[0]) {
		report("off: the path of this folder is too long\n");
		return;
	}
	guard_write(PHASE_LAYER);
	// The file itself, not its folder: the loader does not find a folder whose
	// path has letters like an umlaut, but opens a file there.
	wchar_t manifest[MAX_PATH];
	swprintf_s(manifest, L"%sfsr_upscaler_layer.json", g_dir);
	g_old_path = env_append(L"VK_ADD_LAYER_PATH", manifest);
	g_old_layers = env_append(L"VK_INSTANCE_LAYERS", L"" LAYER_NAME);
	g_env_set = true;
}

// Child processes must not inherit the layer.
static void layer_env_restore() {
	if (!g_env_set) {
		return;
	}
	g_env_set = false;
	SetEnvironmentVariableW(L"VK_ADD_LAYER_PATH", g_old_path);
	SetEnvironmentVariableW(L"VK_INSTANCE_LAYERS", g_old_layers);
	guard_write(PHASE_IDLE);
}

static void on_initialize(void *, GDExtensionInitializationLevel level) {
	if (level == GDEXTENSION_INITIALIZATION_CORE) {
		layer_enable();
	} else if (level == GDEXTENSION_INITIALIZATION_SCENE) {
		layer_env_restore();
		register_classes();
	}
}

static void on_deinitialize(void *, GDExtensionInitializationLevel level) {
	if (level == GDEXTENSION_INITIALIZATION_SCENE) {
		device_lost_contexts(VK_NULL_HANDLE);
		GdString cls;
		gd.string_name_new(&cls, "FsrNative", true);
		gd.unregister_class(g_library, &cls);
	}
}

EXPORT GDExtensionBool fsr_upscaler_init(GDExtensionInterfaceGetProcAddress get, GDExtensionClassLibraryPtr library, GDExtensionInitialization *init) {
	g_library = library;
	gd.string_name_new = (GDExtensionInterfaceStringNameNewWithLatin1Chars)get("string_name_new_with_latin1_chars");
	gd.string_new = (GDExtensionInterfaceStringNewWithUtf8Chars)get("string_new_with_utf8_chars");
	gd.bytes_at = (GDExtensionInterfacePackedByteArrayOperatorIndexConst)get("packed_byte_array_operator_index_const");
	gd.register_class = (GDExtensionInterfaceClassdbRegisterExtensionClass5)get("classdb_register_extension_class5");
	gd.register_method = (GDExtensionInterfaceClassdbRegisterExtensionClassMethod)get("classdb_register_extension_class_method");
	gd.unregister_class = (GDExtensionInterfaceClassdbUnregisterExtensionClass)get("classdb_unregister_extension_class");
	gd.construct = (GDExtensionInterfaceClassdbConstructObject2)get("classdb_construct_object2");
	gd.set_instance = (GDExtensionInterfaceObjectSetInstance)get("object_set_instance");
	GDExtensionInterfaceGetVariantFromTypeConstructor from = (GDExtensionInterfaceGetVariantFromTypeConstructor)get("get_variant_from_type_constructor");
	GDExtensionInterfaceGetVariantToTypeConstructor to = (GDExtensionInterfaceGetVariantToTypeConstructor)get("get_variant_to_type_constructor");
	GDExtensionInterfaceVariantGetPtrDestructor destructor = (GDExtensionInterfaceVariantGetPtrDestructor)get("variant_get_ptr_destructor");
	if (!gd.string_name_new || !gd.string_new || !gd.bytes_at || !gd.register_class || !gd.register_method || !gd.unregister_class || !gd.construct || !gd.set_instance || !from || !to || !destructor) {
		return false;
	}
	gd.variant_from_int = from(GDEXTENSION_VARIANT_TYPE_INT);
	gd.variant_from_string = from(GDEXTENSION_VARIANT_TYPE_STRING);
	gd.int_from_variant = to(GDEXTENSION_VARIANT_TYPE_INT);
	gd.bytes_from_variant = to(GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY);
	gd.string_free = destructor(GDEXTENSION_VARIANT_TYPE_STRING);
	gd.bytes_free = destructor(GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY);
	init->minimum_initialization_level = GDEXTENSION_INITIALIZATION_CORE;
	init->initialize = on_initialize;
	init->deinitialize = on_deinitialize;
	return true;
}
