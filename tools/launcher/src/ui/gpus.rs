//! Enumerate Vulkan 1.3 physical devices dynamically (matching gpu/vk/vk_main.cpp).

use std::ffi::{c_char, c_void};
use std::ptr;

const VK_STRUCTURE_TYPE_APPLICATION_INFO: u32 = 0;
const VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO: u32 = 1;
const VK_API_VERSION_1_3: u32 = (1 << 22) | (3 << 12);
const VK_SUCCESS: i32 = 0;

#[repr(C)]
struct VkApplicationInfo {
    s_type: u32,
    p_next: *const c_void,
    p_application_name: *const c_char,
    application_version: u32,
    p_engine_name: *const c_char,
    engine_version: u32,
    api_version: u32,
}

#[repr(C)]
struct VkInstanceCreateInfo {
    s_type: u32,
    p_next: *const c_void,
    flags: u32,
    p_application_info: *const VkApplicationInfo,
    enabled_layer_count: u32,
    pp_enabled_layer_names: *const *const c_char,
    enabled_extension_count: u32,
    pp_enabled_extension_names: *const *const c_char,
}

#[repr(C)]
struct VkPhysicalDeviceProperties {
    api_version: u32,
    driver_version: u32,
    vendor_id: u32,
    device_id: u32,
    device_type: u32,
    device_name: [u8; 256],
    pipeline_cache_uuid: [u8; 16],
    _limits_and_sparse: [u64; 72],
}

impl Default for VkPhysicalDeviceProperties {
    fn default() -> Self {
        Self {
            api_version: 0,
            driver_version: 0,
            vendor_id: 0,
            device_id: 0,
            device_type: 0,
            device_name: [0; 256],
            pipeline_cache_uuid: [0; 16],
            _limits_and_sparse: [0; 72],
        }
    }
}

type VkInstance = *mut c_void;
type VkPhysicalDevice = *mut c_void;
type PfnVoid = unsafe extern "system" fn();
type PfnGetInstanceProcAddr = unsafe extern "system" fn(VkInstance, *const c_char) -> Option<PfnVoid>;
type PfnCreateInstance = unsafe extern "system" fn(*const VkInstanceCreateInfo, *const c_void, *mut VkInstance) -> i32;
type PfnDestroyInstance = unsafe extern "system" fn(VkInstance, *const c_void);
type PfnEnumeratePhysicalDevices = unsafe extern "system" fn(VkInstance, *mut u32, *mut VkPhysicalDevice) -> i32;
type PfnGetPhysicalDeviceProperties = unsafe extern "system" fn(VkPhysicalDevice, *mut VkPhysicalDeviceProperties);

struct VulkanLib(crate::sys::LoadedLib);

impl VulkanLib {
    fn open() -> Option<Self> {
        #[cfg(target_os = "macos")]
        const NAMES: &[&std::ffi::CStr] = &[
            c"libvulkan.1.dylib",
            c"libvulkan.dylib",
            c"libMoltenVK.dylib",
            c"/opt/homebrew/lib/libvulkan.1.dylib",
            c"/usr/local/lib/libvulkan.1.dylib",
        ];
        #[cfg(windows)]
        const NAMES: &[&std::ffi::CStr] = &[c"vulkan-1.dll"];
        #[cfg(not(any(target_os = "macos", windows)))]
        const NAMES: &[&std::ffi::CStr] = &[c"libvulkan.so.1", c"libvulkan.so"];
        NAMES.iter().find_map(|n| crate::sys::LoadedLib::open(n).map(Self))
    }

    fn sym(&self, name: &std::ffi::CStr) -> *mut c_void { self.0.sym(name) }
}

fn cstr_name(raw: &[u8; 256]) -> String {
    let nul = raw.iter().position(|&b| b == 0).unwrap_or(raw.len());
    String::from_utf8_lossy(&raw[..nul]).trim().to_string()
}

/// Return Vulkan 1.3 device names in the exact order `vk_main.cpp` indexes them.
/// Returns `None` if Vulkan could not be loaded or an instance failed to start.
pub fn enumerate_vulkan_1_3() -> Option<Vec<String>> {
    let lib = VulkanLib::open()?;
    let gipa_ptr = lib.sym(c"vkGetInstanceProcAddr");
    if gipa_ptr.is_null() {
        return None;
    }
    // SAFETY: the symbol was found and is Vulkan's vkGetInstanceProcAddr.
    let gipa: PfnGetInstanceProcAddr = unsafe { std::mem::transmute(gipa_ptr) };
    // SAFETY: null instance is allowed for vkGetInstanceProcAddr; the name is NUL-terminated.
    let create_ptr = unsafe { gipa(ptr::null_mut(), c"vkCreateInstance".as_ptr()) }?;
    // SAFETY: a non-null vkGetInstanceProcAddr result for vkCreateInstance has this signature.
    let create_instance: PfnCreateInstance = unsafe { std::mem::transmute(create_ptr) };

    let app_name = b"afterglow\0";
    let app = VkApplicationInfo {
        s_type: VK_STRUCTURE_TYPE_APPLICATION_INFO,
        p_next: ptr::null(),
        p_application_name: app_name.as_ptr().cast(),
        application_version: 0,
        p_engine_name: ptr::null(),
        engine_version: 0,
        api_version: VK_API_VERSION_1_3,
    };
    let ci = VkInstanceCreateInfo {
        s_type: VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        p_next: ptr::null(),
        flags: 0,
        p_application_info: &app,
        enabled_layer_count: 0,
        pp_enabled_layer_names: ptr::null(),
        enabled_extension_count: 0,
        pp_enabled_extension_names: ptr::null(),
    };
    let mut inst: VkInstance = ptr::null_mut();
    // SAFETY: `ci` and `app` are valid Vulkan structs for the call.
    if unsafe { create_instance(&ci, ptr::null(), &mut inst) } != VK_SUCCESS || inst.is_null() {
        return None;
    }

    // SAFETY: a non-null result for each named Vulkan function has that function's signature.
    let destroy: Option<PfnDestroyInstance> =
        unsafe { gipa(inst, c"vkDestroyInstance".as_ptr()).map(|p| std::mem::transmute(p)) };
    // SAFETY: as above; vkEnumeratePhysicalDevices has this signature.
    let enum_devs: Option<PfnEnumeratePhysicalDevices> =
        unsafe { gipa(inst, c"vkEnumeratePhysicalDevices".as_ptr()).map(|p| std::mem::transmute(p)) };
    // SAFETY: as above; vkGetPhysicalDeviceProperties has this signature.
    let get_props: Option<PfnGetPhysicalDeviceProperties> =
        unsafe { gipa(inst, c"vkGetPhysicalDeviceProperties".as_ptr()).map(|p| std::mem::transmute(p)) };

    let names = (|| {
        let enum_devs = enum_devs?;
        let get_props = get_props?;
        let mut count = 0u32;
        // SAFETY: a null device array queries the count for this live instance.
        if unsafe { enum_devs(inst, &mut count, ptr::null_mut()) } < 0 {
            return None;
        }
        let mut devs = vec![ptr::null_mut(); count as usize];
        // SAFETY: `devs` holds `count` writable slots for the same instance.
        if count > 0 && unsafe { enum_devs(inst, &mut count, devs.as_mut_ptr()) } < 0 {
            return None;
        }
        devs.truncate(count as usize);
        let mut out = Vec::new();
        for d in devs {
            let mut props = VkPhysicalDeviceProperties::default();
            // SAFETY: `d` is a physical device returned by vkEnumeratePhysicalDevices.
            unsafe { get_props(d, &mut props) };
            if props.api_version >= VK_API_VERSION_1_3 {
                let name = cstr_name(&props.device_name);
                out.push(if name.is_empty() { format!("Device {}", out.len()) } else { name });
            }
        }
        Some(out)
    })();

    if let Some(d) = destroy {
        // SAFETY: `inst` was created by create_instance and destroy is its vkDestroyInstance.
        unsafe { d(inst, ptr::null()) };
    }
    names
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn vulkan_device_name_parses_cstr_bytes() {
        let mut buf = [0u8; 256];
        let src = b"AMD Radeon RX 6900 XT ";
        buf[..src.len()].copy_from_slice(src);
        assert_eq!(cstr_name(&buf), "AMD Radeon RX 6900 XT");
    }

    #[test]
    fn enumerate_vulkan_runs_without_panicking() {
        let _ = enumerate_vulkan_1_3();
    }
}
