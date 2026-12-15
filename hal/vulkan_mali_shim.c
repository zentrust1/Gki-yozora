/*
 * vulkan.mali.so — HAL Vulkan Android tipis yang membungkus ICD Mesa PanVK.
 *
 * Android memuat driver Vulkan sistem lewat HAL (HAL_MODULE_INFO_SYM, id "vulkan"),
 * bukan lewat antarmuka ICD (vk_icdGetInstanceProcAddr). PanVK rilis hanya
 * mengekspor ICD, jadi shim ini:
 *   1. mengekspor HAL_MODULE_INFO_SYM dan membuka perangkat "vk0";
 *   2. dlopen ICD PanVK dan meneruskan CreateInstance / GetInstanceProcAddr /
 *      EnumerateInstanceExtensionProperties ke ICD;
 *   3. mengganti kata pertama setiap handle dispatchable (VkPhysicalDevice,
 *      VkDevice, VkQueue, VkCommandBuffer) dari magic ICD (0x01CDC0DE) menjadi
 *      magic HAL (0xAADDC0DE), yang diminta loader Android.
 *
 * Struktur hw_module_t / hw_device_t / hwvulkan_device_t ditulis ulang dari
 * hardware/hardware.h dan hardware/hwvulkan.h (AOSP). Belum diuji di perangkat.
 */
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <android/log.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#define TAG "yozora-vkhal"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

/* ---- hardware/hardware.h ------------------------------------------------ */
#define MAKE_TAG_CONSTANT(A, B, C, D) \
    (((A) << 24) | ((B) << 16) | ((C) << 8) | (D))
#define HARDWARE_MODULE_TAG MAKE_TAG_CONSTANT('H', 'W', 'M', 'T')
#define HARDWARE_DEVICE_TAG MAKE_TAG_CONSTANT('H', 'W', 'D', 'T')
#define HARDWARE_MAKE_API_VERSION(maj, min) \
    ((((maj) & 0xff) << 8) | ((min) & 0xff))
#define HARDWARE_MAKE_API_VERSION_2(maj, min, hdr) \
    ((((maj) & 0xff) << 24) | (((min) & 0xff) << 16) | ((hdr) & 0xffff))
#define HARDWARE_HAL_API_VERSION HARDWARE_MAKE_API_VERSION(1, 0)

struct hw_module_t;
struct hw_device_t;

typedef struct hw_module_methods_t {
    int (*open)(const struct hw_module_t *module, const char *id,
                struct hw_device_t **device);
} hw_module_methods_t;

typedef struct hw_module_t {
    uint32_t tag;
    uint16_t module_api_version;
    uint16_t hal_api_version;
    const char *id;
    const char *name;
    const char *author;
    hw_module_methods_t *methods;
    void *dso;
    uint64_t reserved[32 - 7];
} hw_module_t;

typedef struct hw_device_t {
    uint32_t tag;
    uint32_t version;
    struct hw_module_t *module;
    uint64_t reserved[12];
    int (*close)(struct hw_device_t *device);
} hw_device_t;

/* ---- hardware/hwvulkan.h ------------------------------------------------ */
#define HWVULKAN_HARDWARE_MODULE_ID "vulkan"
#define HWVULKAN_DEVICE_0 "vk0"
#define HWVULKAN_HEADER_VERSION 1
#define HWVULKAN_MODULE_API_VERSION_0_1 HARDWARE_MAKE_API_VERSION(0, 1)
#define HWVULKAN_DEVICE_API_VERSION_0_1 \
    HARDWARE_MAKE_API_VERSION_2(0, 1, HWVULKAN_HEADER_VERSION)
#define HWVULKAN_DISPATCH_MAGIC 0xAADDC0DEu

typedef struct hwvulkan_module_t {
    struct hw_module_t common;
} hwvulkan_module_t;

typedef struct hwvulkan_device_t {
    struct hw_device_t common;
    PFN_vkEnumerateInstanceExtensionProperties EnumerateInstanceExtensionProperties;
    PFN_vkCreateInstance CreateInstance;
    PFN_vkGetInstanceProcAddr GetInstanceProcAddr;
} hwvulkan_device_t;

/* ---- ICD ---------------------------------------------------------------- */
static const char *const kIcdPaths[] = {
    "/vendor/lib64/hw/panvk_icd.so",
    "/system/vendor/lib64/hw/panvk_icd.so",
};

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static void *g_icd;
static PFN_vkGetInstanceProcAddr g_icd_gipa;
static VkInstance g_instance; /* instance terakhir yang dibuat */

static void load_icd(void) {
    for (size_t i = 0; i < sizeof(kIcdPaths) / sizeof(kIcdPaths[0]); i++) {
        g_icd = dlopen(kIcdPaths[i], RTLD_NOW | RTLD_LOCAL);
        if (g_icd) {
            LOGI("ICD dimuat dari %s", kIcdPaths[i]);
            break;
        }
        LOGE("dlopen %s gagal: %s", kIcdPaths[i], dlerror());
    }
    if (!g_icd) return;
    g_icd_gipa = (PFN_vkGetInstanceProcAddr)dlsym(g_icd, "vk_icdGetInstanceProcAddr");
    if (!g_icd_gipa) {
        LOGE("vk_icdGetInstanceProcAddr tidak ada di ICD");
        return;
    }
    /* Negosiasi antarmuka ICD (jika ada) agar perilaku ICD sama seperti saat dipakai loader. */
    typedef VkResult (*PFN_neg)(uint32_t *);
    PFN_neg neg = (PFN_neg)dlsym(g_icd, "vk_icdNegotiateLoaderICDInterfaceVersion");
    if (neg) {
        uint32_t v = 5;
        neg(&v);
    }
}

static int icd_ready(void) {
    pthread_once(&g_once, load_icd);
    return g_icd_gipa != NULL;
}

static inline void set_hal_magic(void *handle) {
    if (handle) *(uintptr_t *)handle = HWVULKAN_DISPATCH_MAGIC;
}

/* ---- pembungkus fungsi yang mengembalikan handle dispatchable ---------- */
static VKAPI_ATTR VkResult VKAPI_CALL w_CreateDevice(
    VkPhysicalDevice pd, const VkDeviceCreateInfo *ci,
    const VkAllocationCallbacks *a, VkDevice *out) {
    PFN_vkCreateDevice real = (PFN_vkCreateDevice)g_icd_gipa(g_instance, "vkCreateDevice");
    if (!real) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = real(pd, ci, a, out);
    if (r == VK_SUCCESS) set_hal_magic(*out);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL w_EnumeratePhysicalDevices(
    VkInstance inst, uint32_t *count, VkPhysicalDevice *devs) {
    PFN_vkEnumeratePhysicalDevices real =
        (PFN_vkEnumeratePhysicalDevices)g_icd_gipa(inst, "vkEnumeratePhysicalDevices");
    if (!real) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = real(inst, count, devs);
    if (devs && (r == VK_SUCCESS || r == VK_INCOMPLETE))
        for (uint32_t i = 0; i < *count; i++) set_hal_magic(devs[i]);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL w_EnumeratePhysicalDeviceGroups(
    VkInstance inst, uint32_t *count, VkPhysicalDeviceGroupProperties *props) {
    PFN_vkEnumeratePhysicalDeviceGroups real =
        (PFN_vkEnumeratePhysicalDeviceGroups)g_icd_gipa(inst, "vkEnumeratePhysicalDeviceGroups");
    if (!real) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = real(inst, count, props);
    if (props && (r == VK_SUCCESS || r == VK_INCOMPLETE))
        for (uint32_t i = 0; i < *count; i++)
            for (uint32_t j = 0; j < props[i].physicalDeviceCount; j++)
                set_hal_magic(props[i].physicalDevices[j]);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL w_GetDeviceQueue(
    VkDevice dev, uint32_t family, uint32_t index, VkQueue *q) {
    PFN_vkGetDeviceQueue real = (PFN_vkGetDeviceQueue)g_icd_gipa(g_instance, "vkGetDeviceQueue");
    if (!real) return;
    real(dev, family, index, q);
    if (q) set_hal_magic(*q);
}

static VKAPI_ATTR void VKAPI_CALL w_GetDeviceQueue2(
    VkDevice dev, const VkDeviceQueueInfo2 *info, VkQueue *q) {
    PFN_vkGetDeviceQueue2 real = (PFN_vkGetDeviceQueue2)g_icd_gipa(g_instance, "vkGetDeviceQueue2");
    if (!real) return;
    real(dev, info, q);
    if (q) set_hal_magic(*q);
}

static VKAPI_ATTR VkResult VKAPI_CALL w_AllocateCommandBuffers(
    VkDevice dev, const VkCommandBufferAllocateInfo *info, VkCommandBuffer *cbs) {
    PFN_vkAllocateCommandBuffers real =
        (PFN_vkAllocateCommandBuffers)g_icd_gipa(g_instance, "vkAllocateCommandBuffers");
    if (!real) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = real(dev, info, cbs);
    if (r == VK_SUCCESS)
        for (uint32_t i = 0; i < info->commandBufferCount; i++) set_hal_magic(cbs[i]);
    return r;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL hal_GetInstanceProcAddr(
    VkInstance inst, const char *name);

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL w_GetDeviceProcAddr(
    VkDevice dev, const char *name) {
    if (!strcmp(name, "vkGetDeviceQueue")) return (PFN_vkVoidFunction)w_GetDeviceQueue;
    if (!strcmp(name, "vkGetDeviceQueue2")) return (PFN_vkVoidFunction)w_GetDeviceQueue2;
    if (!strcmp(name, "vkAllocateCommandBuffers")) return (PFN_vkVoidFunction)w_AllocateCommandBuffers;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)w_GetDeviceProcAddr;
    PFN_vkGetDeviceProcAddr real = (PFN_vkGetDeviceProcAddr)g_icd_gipa(g_instance, "vkGetDeviceProcAddr");
    return real ? real(dev, name) : NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL hal_GetInstanceProcAddr(
    VkInstance inst, const char *name) {
    if (!name || !icd_ready()) return NULL;
    if (!strcmp(name, "vkCreateDevice")) return (PFN_vkVoidFunction)w_CreateDevice;
    if (!strcmp(name, "vkEnumeratePhysicalDevices")) return (PFN_vkVoidFunction)w_EnumeratePhysicalDevices;
    if (!strcmp(name, "vkEnumeratePhysicalDeviceGroups") ||
        !strcmp(name, "vkEnumeratePhysicalDeviceGroupsKHR"))
        return (PFN_vkVoidFunction)w_EnumeratePhysicalDeviceGroups;
    if (!strcmp(name, "vkGetDeviceQueue")) return (PFN_vkVoidFunction)w_GetDeviceQueue;
    if (!strcmp(name, "vkGetDeviceQueue2")) return (PFN_vkVoidFunction)w_GetDeviceQueue2;
    if (!strcmp(name, "vkAllocateCommandBuffers")) return (PFN_vkVoidFunction)w_AllocateCommandBuffers;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)w_GetDeviceProcAddr;
    return g_icd_gipa(inst, name);
}

static VKAPI_ATTR VkResult VKAPI_CALL hal_CreateInstance(
    const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *a, VkInstance *out) {
    if (!icd_ready()) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkCreateInstance real = (PFN_vkCreateInstance)g_icd_gipa(NULL, "vkCreateInstance");
    if (!real) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = real(ci, a, out);
    if (r == VK_SUCCESS) {
        g_instance = *out;
        set_hal_magic(*out);
    }
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL hal_EnumerateInstanceExtensionProperties(
    const char *layer, uint32_t *count, VkExtensionProperties *props) {
    if (!icd_ready()) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkEnumerateInstanceExtensionProperties real =
        (PFN_vkEnumerateInstanceExtensionProperties)g_icd_gipa(NULL, "vkEnumerateInstanceExtensionProperties");
    if (!real) return VK_ERROR_INITIALIZATION_FAILED;
    return real(layer, count, props);
}

/* ---- HAL ---------------------------------------------------------------- */
static int hal_close(struct hw_device_t *dev) {
    (void)dev;
    return 0;
}

extern hwvulkan_module_t HAL_MODULE_INFO_SYM;

static hwvulkan_device_t g_device = {
    .common = {
        .tag = HARDWARE_DEVICE_TAG,
        .version = HWVULKAN_DEVICE_API_VERSION_0_1,
        .module = &HAL_MODULE_INFO_SYM.common,
        .close = hal_close,
    },
    .EnumerateInstanceExtensionProperties = hal_EnumerateInstanceExtensionProperties,
    .CreateInstance = hal_CreateInstance,
    .GetInstanceProcAddr = hal_GetInstanceProcAddr,
};

static int hal_open(const struct hw_module_t *module, const char *id,
                    struct hw_device_t **device) {
    (void)module;
    if (strcmp(id, HWVULKAN_DEVICE_0) != 0) return -22; /* -EINVAL */
    if (!icd_ready()) return -19;                       /* -ENODEV */
    *device = &g_device.common;
    return 0;
}

static hw_module_methods_t g_methods = {.open = hal_open};

__attribute__((visibility("default"))) hwvulkan_module_t HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = HWVULKAN_MODULE_API_VERSION_0_1,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = HWVULKAN_HARDWARE_MODULE_ID,
        .name = "Yozora PanVK Vulkan HAL shim",
        .author = "zentrust1",
        .methods = &g_methods,
    },
};
