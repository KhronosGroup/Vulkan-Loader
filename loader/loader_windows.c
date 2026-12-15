/*
 *
 * Copyright (c) 2014-2022 The Khronos Group Inc.
 * Copyright (c) 2014-2022 Valve Corporation
 * Copyright (c) 2014-2022 LunarG, Inc.
 * Copyright (C) 2015 Google Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * Author: Jon Ashburn <jon@lunarg.com>
 * Author: Courtney Goeltzenleuchter <courtney@LunarG.com>
 * Author: Chia-I Wu <olvaffe@gmail.com>
 * Author: Chia-I Wu <olv@lunarg.com>
 * Author: Mark Lobodzinski <mark@LunarG.com>
 * Author: Lenny Komow <lenny@lunarg.com>
 * Author: Charles Giessen <charles@lunarg.com>
 *
 */
// Windows only header file, guard it so that accidental inclusion doesn't cause unknown header include errors
#if defined(_WIN32)

// This needs to be defined first, or else we'll get redefinitions on NTSTATUS values
#define UMDF_USING_NTSTATUS
#include <ntstatus.h>

#include "loader_windows.h"

#include "allocation.h"
#include "loader_environment.h"
#include "loader.h"
#include "log.h"

#include <cfgmgr32.h>
#include <initguid.h>
#include <devpkey.h>
#include <winternl.h>
#include <strsafe.h>
#if defined(__MINGW32__)
#undef strcpy  // fix error with redefined strcpy when building with MinGW-w64
#endif
#include <dxgi1_6.h>
#include "adapters.h"

#if !defined(__MINGW32__)
// not yet available with MinGW-w64 stable
#include <appmodel.h>
#endif

#if !defined(NDEBUG) && !defined(_DLL)
#include <crtdbg.h>
#endif

typedef HRESULT(APIENTRY* PFN_CreateDXGIFactory1)(REFIID riid, void** ppFactory);
PFN_CreateDXGIFactory1 fpCreateDXGIFactory1;

// Empty function just so windows_initialization can find the current module location
void function_for_finding_the_current_module(void) {}

void windows_initialization(void) {
    wchar_t dll_location[MAX_PATH];
    HMODULE module_handle = NULL;

    // Get a module handle to a static function inside of this source
    if (GetModuleHandleEx(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          (LPCSTR)&function_for_finding_the_current_module, &module_handle) != 0 &&
        GetModuleFileNameW(module_handle, dll_location, MAX_PATH) != 0) {
        loader_log_wide(NULL, VULKAN_LOADER_INFO_BIT, 0, L"Using Vulkan Loader %ls", dll_location);
    }

    // This is needed to ensure that newer APIs are available right away
    // and not after the first call that has been statically linked
    LoadLibraryEx("gdi32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);

    wchar_t systemPath[MAX_PATH] = L"";
    GetSystemDirectoryW(systemPath, MAX_PATH);
    StringCchCatW(systemPath, MAX_PATH, L"\\dxgi.dll");
    HMODULE dxgi_module = LoadLibraryW(systemPath);
    fpCreateDXGIFactory1 =
        dxgi_module == NULL ? NULL : (PFN_CreateDXGIFactory1)(void*)GetProcAddress(dxgi_module, "CreateDXGIFactory1");

#if !defined(NDEBUG) && !defined(_DLL)
    // When linking statically to the MSVC C runtime, we want to silence these warnings to prevent popups when compiled in debug
    // mode. However, we do not want to configure these options if we linked dynamically to the MSVC C runtime, as it applies to
    // everything using the same MSVC C runtime DLL.
    _set_error_mode(_OUT_TO_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
#endif
}

BOOL WINAPI DllMain(HINSTANCE hinstance, DWORD reason, LPVOID reserved) {
    (void)hinstance;
    switch (reason) {
        case DLL_PROCESS_ATTACH:
            // Only initialize necessary sync primitives
            loader_platform_thread_create_mutex(&loader_lock);
            loader_platform_thread_create_mutex(&loader_preload_icd_lock);
            init_global_loader_settings();
            break;
        case DLL_PROCESS_DETACH:
            if (NULL == reserved) {
                loader_release();
            }
            break;
        default:
            // Do nothing
            break;
    }
    return TRUE;
}

static wchar_t* loader_get_next_path_wide(wchar_t* path) {
    uint32_t len;
    wchar_t* next;

    if (path == NULL) return NULL;
    next = wcschr(path, PATH_SEPARATOR);
    if (next == NULL) {
        len = (uint32_t)wcslen(path);
        next = path + len;
    } else {
        *next = '\0';
        next++;
    }

    return next;
}

// Append the JSON path data to the list and allocate/grow the list if it's not large enough.
// Function returns true if filename was appended to reg_data list.
// Caller should free reg_data.
VkResult windows_add_json_entry(const struct loader_instance* inst, struct loader_string_list* search_paths,
                                LPCWSTR key_name,  // key name - used for debug prints - i.e. VulkanDriverName
                                DWORD key_type,    // key data type
                                LPWSTR json_path,  // JSON string to add to the list reg_data
                                size_t json_size   // size in bytes of json_path
) {
    VkResult res = VK_SUCCESS;
    char* curr_filename_narrow = NULL;
    size_t curr_filename_narrow_len = 0;

    for (wchar_t* curr_filename = json_path; curr_filename[0] != '\0'; curr_filename += wcslen(curr_filename) + 1) {
        // Make sure we don't continue reading past the end of the buffer
        if (curr_filename - json_path >= (long long)(json_size / sizeof(wchar_t))) {
            break;
        }

        bool oom = false;
        curr_filename_narrow = loader_convert_wchar_to_char_realloc(inst, curr_filename, &oom, VK_SYSTEM_ALLOCATION_SCOPE_COMMAND,
                                                                    curr_filename_narrow, &curr_filename_narrow_len);
        if (oom) {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        if (curr_filename_narrow) {
            // str_len excludes the null terminator, while the convert function includes it. Offset accordingly.
            res = copy_str_to_string_list_if_unique(inst, search_paths, curr_filename_narrow, curr_filename_narrow_len - 1);

            if (res == VK_SUCCESS) {
                loader_log_wide(inst, VULKAN_LOADER_INFO_BIT, 0,
                                L"windows_add_json_entry: Located json file \"%ls\" from PnP registry: %ls", curr_filename,
                                key_name);
            } else {
                goto out;
            }
        }

        if (key_type == REG_SZ) {
            break;
        }
    }
out:
    loader_instance_heap_free(inst, curr_filename_narrow);
    return res;
}

// Find the list of registry files (names VulkanDriverName/VulkanDriverNameWow) in hkr.
//
// This function looks for filename in given device handle, filename is then added to return list
// function return true if filename was appended to reg_data list
// If error occurs result is updated with failure reason
VkResult windows_get_device_registry_entry(const struct loader_instance* inst, struct loader_string_list* search_paths,
                                           DEVINST dev_id, LPCWSTR value_name) {
    VkResult res = VK_SUCCESS;
    HKEY hkrKey = INVALID_HANDLE_VALUE;
    DWORD requiredSize, data_type;
    wchar_t* manifest_path = NULL;

    CONFIGRET status = CM_Open_DevNode_Key(dev_id, KEY_QUERY_VALUE, 0, RegDisposition_OpenExisting, &hkrKey, CM_REGISTRY_SOFTWARE);
    if (status != CR_SUCCESS) {
        loader_log(inst, VULKAN_LOADER_WARN_BIT | VULKAN_LOADER_DRIVER_BIT, 0,
                   "windows_get_device_registry_entry: Failed to open registry key for DeviceID(%ld)", dev_id);
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }

    // query value
    LSTATUS ret = RegQueryValueExW(hkrKey, value_name, NULL, NULL, NULL, &requiredSize);

    if (ret != ERROR_SUCCESS) {
        if (ret == ERROR_FILE_NOT_FOUND) {
            loader_log_wide(inst, VULKAN_LOADER_DEBUG_BIT | VULKAN_LOADER_DRIVER_BIT, 0,
                            L"windows_get_device_registry_entry: Device ID(%ld) Does not contain a value for \"%ls\"", dev_id,
                            value_name);
        } else {
            loader_log_wide(inst, VULKAN_LOADER_INFO_BIT | VULKAN_LOADER_DRIVER_BIT, 0,
                            L"windows_get_device_registry_entry: DeviceID(%ld) Failed to obtain %ls size", dev_id, value_name);
        }
        goto out;
    }

    // Registry string values are not guaranteed to be stored with a terminating null (see RegQueryValueExW). Reserve an extra
    // 2 wchar_t's so the value can be terminated after it is read.
    manifest_path = loader_instance_heap_calloc(inst, requiredSize + 2 * sizeof(wchar_t), VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
    if (manifest_path == NULL) {
        loader_log(inst, VULKAN_LOADER_ERROR_BIT | VULKAN_LOADER_DRIVER_BIT, 0,
                   "windows_get_device_registry_entry: Failed to allocate space for DriverName.");
        res = VK_ERROR_OUT_OF_HOST_MEMORY;
        goto out;
    }

    ret = RegQueryValueExW(hkrKey, value_name, NULL, &data_type, (BYTE*)manifest_path, &requiredSize);

    if (ret != ERROR_SUCCESS) {
        loader_log_wide(inst, VULKAN_LOADER_ERROR_BIT | VULKAN_LOADER_DRIVER_BIT, 0,
                        L"windows_get_device_registry_entry: DeviceID(%ld) Failed to obtain %ls", dev_id, value_name);
        res = VK_ERROR_INCOMPATIBLE_DRIVER;
        goto out;
    }

    if (data_type != REG_SZ && data_type != REG_MULTI_SZ) {
        loader_log_wide(inst, VULKAN_LOADER_ERROR_BIT | VULKAN_LOADER_DRIVER_BIT, 0,
                        L"windows_get_device_registry_entry: Invalid %ls data type. Expected REG_SZ or REG_MULTI_SZ.", value_name);
        res = VK_ERROR_INCOMPATIBLE_DRIVER;
        goto out;
    }

    // requiredSize now holds the number of bytes RegQueryValueExW wrote, which is at most the size queried for the
    // allocation, so the two terminators always fit. This keeps the walk in windows_add_json_entry in bounds.
    manifest_path[requiredSize / sizeof(wchar_t)] = L'\0';
    manifest_path[requiredSize / sizeof(wchar_t) + 1] = L'\0';

    res = windows_add_json_entry(inst, search_paths, value_name, data_type, manifest_path, requiredSize);

out:
    loader_instance_heap_free(inst, manifest_path);
    RegCloseKey(hkrKey);
    return res;
}

// Find the list of registry files (names VulkanDriverName/VulkanDriverNameWow) in hkr .
//
// This function looks for display devices and childish software components
// for a list of files which are added to a returned list (function return
// value).
// Function return is a string with a ';'  separated list of filenames.
// Function return is NULL if no valid name/value pairs  are found in the key,
// or the key is not found.
//
// *reg_data contains a string list of filenames as pointer.
// When done using the returned string list, the caller should free the pointer.
VkResult windows_get_device_registry_files(const struct loader_instance* inst, uint32_t log_target_flag,
                                           struct loader_string_list* search_paths, LPCWSTR value_name) {
    const wchar_t* softwareComponentGUID = L"{5c4c3332-344d-483c-8739-259e934c9cc8}";
    const wchar_t* displayGUID = L"{4d36e968-e325-11ce-bfc1-08002be10318}";
#if defined(CM_GETIDLIST_FILTER_PRESENT)
    const ULONG flags = CM_GETIDLIST_FILTER_CLASS | CM_GETIDLIST_FILTER_PRESENT;
#else
    const ULONG flags = 0x300;
#endif

    wchar_t childGuid[MAX_GUID_STRING_LEN + 2];  // +2 for brackets {}
    for (uint32_t i = 0; i < MAX_GUID_STRING_LEN + 2; i++) {
        childGuid[i] = L'\0';
    }
    ULONG childGuidSize = sizeof(childGuid);

    DEVINST devID = 0, childID = 0;
    wchar_t* pDeviceNames = NULL;
    ULONG deviceNamesSize = 0;
    VkResult result = VK_SUCCESS;
    uint32_t search_path_count_before = search_paths->count;

    // if after obtaining the DeviceNameSize, new device is added start over
    do {
        loader_instance_heap_free(inst, pDeviceNames);
        pDeviceNames = NULL;

        CONFIGRET cm_ret = CM_Get_Device_ID_List_SizeW(&deviceNamesSize, displayGUID, flags);
        if (CR_SUCCESS != cm_ret) {
            loader_log(inst, VULKAN_LOADER_ERROR_BIT | log_target_flag, 0,
                       "windows_get_device_registry_files: Failed call to CM_Get_Device_ID_List_SizeW with error code %lu", cm_ret);
            return VK_ERROR_INCOMPATIBLE_DRIVER;
        }
        if (deviceNamesSize == 0) {
            break;
        }

        pDeviceNames = loader_instance_heap_calloc(inst, deviceNamesSize * sizeof(wchar_t), VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
        if (pDeviceNames == NULL) {
            loader_log(inst, VULKAN_LOADER_ERROR_BIT | log_target_flag, 0,
                       "windows_get_device_registry_files: Failed to allocate space for display device names.");
            result = VK_ERROR_OUT_OF_HOST_MEMORY;
            return result;
        }
    } while (CM_Get_Device_ID_ListW(displayGUID, pDeviceNames, deviceNamesSize, flags) == CR_BUFFER_SMALL);

    if (pDeviceNames) {
        for (wchar_t* deviceName = pDeviceNames; *deviceName; deviceName += wcslen(deviceName) + 1) {
            CONFIGRET status = CM_Locate_DevNodeW(&devID, deviceName, CM_LOCATE_DEVNODE_NORMAL);
            if (CR_SUCCESS != status) {
                loader_log_wide(inst, VULKAN_LOADER_ERROR_BIT | log_target_flag, 0,
                                L"windows_get_device_registry_files: failed to open DevNode %ls", deviceName);
                continue;
            }
            ULONG ulStatus, ulProblem;
            status = CM_Get_DevNode_Status(&ulStatus, &ulProblem, devID, 0);

            if (CR_SUCCESS != status) {
                loader_log_wide(inst, VULKAN_LOADER_ERROR_BIT | log_target_flag, 0,
                                L"windows_get_device_registry_files: failed to probe device status %ls", deviceName);
                continue;
            }
            if ((ulStatus & DN_HAS_PROBLEM) && (ulProblem == CM_PROB_NEED_RESTART || ulProblem == DN_NEED_RESTART)) {
                loader_log_wide(inst, VULKAN_LOADER_INFO_BIT | log_target_flag, 0,
                                L"windows_get_device_registry_files: device %ls is pending reboot, skipping ...", deviceName);
                continue;
            }

            loader_log_wide(inst, VULKAN_LOADER_INFO_BIT | log_target_flag, 0,
                            L"windows_get_device_registry_files: opening device %ls", deviceName);

            result = windows_get_device_registry_entry(inst, search_paths, devID, value_name);
            if (result == VK_ERROR_OUT_OF_HOST_MEMORY) {
                break;
            }

            status = CM_Get_Child(&childID, devID, 0);
            if (status != CR_SUCCESS) {
                loader_log(inst, VULKAN_LOADER_INFO_BIT | log_target_flag, 0,
                           "windows_get_device_registry_files: unable to open child-device error:%ld", status);
                continue;
            }

            do {
                wchar_t buffer[MAX_DEVICE_ID_LEN];
                CM_Get_Device_IDW(childID, buffer, MAX_DEVICE_ID_LEN, 0);

                loader_log_wide(inst, VULKAN_LOADER_INFO_BIT | log_target_flag, 0,
                                L"windows_get_device_registry_files: Opening child device %ld - %ls", childID, buffer);

                status = CM_Get_DevNode_Registry_PropertyW(childID, CM_DRP_CLASSGUID, NULL, &childGuid, &childGuidSize, 0);
                if (status != CR_SUCCESS) {
                    loader_log(inst, VULKAN_LOADER_ERROR_BIT | log_target_flag, 0,
                               "windows_get_device_registry_files: unable to obtain GUID for:%ld error:%ld", childID, status);

                    result = VK_ERROR_INCOMPATIBLE_DRIVER;
                    continue;
                }

                if (wcscmp(childGuid, softwareComponentGUID) != 0) {
                    loader_log(inst, VULKAN_LOADER_DEBUG_BIT | log_target_flag, 0,
                               "windows_get_device_registry_files: GUID for %ld is not SoftwareComponent skipping", childID);
                    continue;
                }

                result = windows_get_device_registry_entry(inst, search_paths, childID, value_name);
                if (result != VK_SUCCESS) {
                    return result;
                }

            } while (CM_Get_Sibling(&childID, childID, 0) == CR_SUCCESS);
        }

        loader_instance_heap_free(inst, pDeviceNames);
    }

    if (search_paths->count == search_path_count_before && result != VK_ERROR_OUT_OF_HOST_MEMORY) {
        loader_log(inst, log_target_flag, 0, "windows_get_device_registry_files: found no registry files");
        result = VK_ERROR_INCOMPATIBLE_DRIVER;
    }

    return result;
}

// Find the list of registry files (names within a key) in key "location".
//
// This function looks in the registry (hive = DEFAULT_VK_REGISTRY_HIVE) key as
// given in "location"
// for a list or name/values which are added to a returned list (function return
// value).
// The DWORD values within the key must be 0 or they are skipped.
// Function return is a string with a ';'  separated list of filenames.
// Function return is NULL if no valid name/value pairs  are found in the key,
// or the key is not found.
//
// *reg_data contains a string list of filenames as pointer.
// When done using the returned string list, the caller should free the pointer.
VkResult windows_get_registry_files(const struct loader_instance* inst, wchar_t* location, bool use_secondary_hive,
                                    struct loader_string_list* search_paths) {
    // This list contains all of the allowed ICDs. This allows us to verify that a device is actually present from the vendor
    // specified. This does disallow other vendors, but any new driver should use the device-specific registries anyway.
    const struct {
        const wchar_t* filename;
        unsigned int vendor_id;
    } known_drivers[] = {
#if defined(_WIN64)
        {
            .filename = L"igvk64.json",
            .vendor_id = 0x8086,
        },
        {
            .filename = L"nv-vk64.json",
            .vendor_id = 0x10de,
        },
        {
            .filename = L"amd-vulkan64.json",
            .vendor_id = 0x1002,
        },
        {
            .filename = L"amdvlk64.json",
            .vendor_id = 0x1002,
        },
#else
        {
            .filename = L"igvk32.json",
            .vendor_id = 0x8086,
        },
        {
            .filename = L"nv-vk32.json",
            .vendor_id = 0x10de,
        },
        {
            .filename = L"amd-vulkan32.json",
            .vendor_id = 0x1002,
        },
        {
            .filename = L"amdvlk32.json",
            .vendor_id = 0x1002,
        },
#endif
    };

    LONG rtn_value = 0;
    HKEY hive = DEFAULT_VK_REGISTRY_HIVE, key = {0};
    DWORD access_flags;
    wchar_t name[2048] = {0};
    wchar_t* loc = location;
    wchar_t* next = NULL;
    char* name_narrow = NULL;
    size_t name_narrow_size = 0;
    DWORD name_len = sizeof(name) / sizeof(wchar_t);  // Number of characters in name
    DWORD value = 0;
    DWORD value_size = sizeof(value);
    VkResult result = VK_SUCCESS;
    uint32_t search_path_count_before = search_paths->count;
    IDXGIFactory1* dxgi_factory = NULL;

    bool is_driver = !wcscmp(location, VK_DRIVERS_INFO_REGISTRY_LOC);
    uint32_t log_target_flag = is_driver ? VULKAN_LOADER_DRIVER_BIT : VULKAN_LOADER_LAYER_BIT;

    if (is_driver) {
        HRESULT hres = fpCreateDXGIFactory1(&IID_IDXGIFactory1, (void**)&dxgi_factory);
        if (hres != S_OK) {
            loader_log(inst, VULKAN_LOADER_WARN_BIT | log_target_flag, 0,
                       "windows_get_registry_files: Failed to create dxgi factory for ICD registry verification. No ICDs will be "
                       "added from "
                       "legacy registry locations");
            goto out;
        }
    }

    while (*loc) {
        next = loader_get_next_path_wide(loc);
        access_flags = KEY_QUERY_VALUE;
        rtn_value = RegOpenKeyExW(hive, loc, 0, access_flags, &key);
        if (ERROR_SUCCESS == rtn_value) {
            DWORD idx = 0;
            while (rtn_value == ERROR_SUCCESS) {
                name_len = sizeof(name) / sizeof(wchar_t);  // Reset name_len before calling RegEnumValueW as it writes to it
                value_size = sizeof(value);
                rtn_value = RegEnumValueW(key, idx++, name, &name_len, NULL, NULL, (LPBYTE)&value, &value_size);
                if (rtn_value == ERROR_SUCCESS && value_size == sizeof(value) && value == 0) {
                    // We've now found a json file. If this is an ICD, we still need to check if there is actually a device
                    // that matches this ICD
                    loader_log_wide(
                        inst, VULKAN_LOADER_INFO_BIT | log_target_flag, 0, L"Located json file \"%ls\" from registry \"%ls\\%ls\"",
                        name, hive == DEFAULT_VK_REGISTRY_HIVE ? DEFAULT_VK_REGISTRY_HIVE_STR : SECONDARY_VK_REGISTRY_HIVE_STR,
                        location);
                    if (is_driver) {
                        uint32_t i = 0;
                        // RegEnumValueW wrote the number of characters into name_len, excluding the null terminator
                        for (i = 0; i < sizeof(known_drivers) / sizeof(known_drivers[0]); ++i) {
                            size_t filename_len = wcslen(known_drivers[i].filename);
                            // A name shorter than the filename cannot end with it, and name + name_len - filename_len would
                            // point before the start of the name buffer.
                            if (name_len >= filename_len && !wcscmp(name + name_len - filename_len, known_drivers[i].filename)) {
                                break;
                            }
                        }
                        if (i == sizeof(known_drivers) / sizeof(known_drivers[0])) {
                            loader_log_wide(inst, VULKAN_LOADER_INFO_BIT | log_target_flag, 0,
                                            L"Driver %ls is not recognized as a known driver. It will be assumed to be active",
                                            name);
                        } else {
                            bool found_gpu = false;
                            for (int j = 0;; ++j) {
                                IDXGIAdapter1* adapter;
                                HRESULT hres = dxgi_factory->lpVtbl->EnumAdapters1(dxgi_factory, j, &adapter);
                                if (hres == DXGI_ERROR_NOT_FOUND) {
                                    break;
                                } else if (hres != S_OK) {
                                    loader_log(inst, VULKAN_LOADER_WARN_BIT | log_target_flag, 0,
                                               "Failed to enumerate DXGI adapters at index %d. As a result, drivers may be skipped",
                                               j);
                                    continue;
                                }

                                DXGI_ADAPTER_DESC1 description;
                                hres = adapter->lpVtbl->GetDesc1(adapter, &description);
                                // EnumAdapters1 hands back a reference the loader owns, and description is a copy, so
                                // release it here to cover every path out of the rest of this loop body.
                                adapter->lpVtbl->Release(adapter);
                                if (hres != S_OK) {
                                    loader_log(
                                        inst, VULKAN_LOADER_INFO_BIT | log_target_flag, 0,
                                        "Failed to get DXGI adapter information at index %d. As a result, drivers may be skipped",
                                        j);
                                    continue;
                                }

                                if (description.VendorId == known_drivers[i].vendor_id) {
                                    found_gpu = true;
                                    break;
                                }
                            }

                            if (!found_gpu) {
                                loader_log_wide(inst, VULKAN_LOADER_INFO_BIT | log_target_flag, 0,
                                                L"Dropping driver %ls as no corresponding DXGI adapter was found", name);
                                continue;
                            }
                        }
                    }

                    bool oom = false;
                    name_narrow = loader_convert_wchar_to_char_realloc(inst, name, &oom, VK_SYSTEM_ALLOCATION_SCOPE_COMMAND,
                                                                       name_narrow, &name_narrow_size);
                    if (oom) {
                        result = VK_ERROR_OUT_OF_HOST_MEMORY;
                        RegCloseKey(key);
                        goto out;
                    }
                    if (NULL == name_narrow) {
                        loader_log_wide(
                            inst, VULKAN_LOADER_ERROR_BIT, 0,
                            L"windows_get_registry_files: Failed to convert driver name string wchar_t* \"%ls\" to char*, "
                            "dropping driver",
                            name);
                        continue;
                    }

                    // str_len excludes the null terminator, while the convert function includes it. Offset accordingly.
                    result = copy_str_to_string_list_if_unique(inst, search_paths, name_narrow, name_narrow_size - 1);
                    if (result != VK_SUCCESS) {
                        RegCloseKey(key);
                        goto out;
                    }
                }
            }
            RegCloseKey(key);
        }

        // Advance the location - if the next location is in the secondary hive, then reset the locations and advance the hive
        if (use_secondary_hive && (hive == DEFAULT_VK_REGISTRY_HIVE) && (*next == '\0')) {
            loc = location;
            hive = SECONDARY_VK_REGISTRY_HIVE;
        } else {
            loc = next;
        }
    }

    if (search_paths->count == search_path_count_before && result != VK_ERROR_OUT_OF_HOST_MEMORY) {
        loader_log_wide(inst, log_target_flag, 0, L"Found no registry files in %ls\\%ls",
                        (hive == DEFAULT_VK_REGISTRY_HIVE) ? DEFAULT_VK_REGISTRY_HIVE_STR : SECONDARY_VK_REGISTRY_HIVE_STR,
                        location);
        result = VK_ERROR_INCOMPATIBLE_DRIVER;
    }

out:
    if (is_driver && dxgi_factory != NULL) {
        dxgi_factory->lpVtbl->Release(dxgi_factory);
    }
    loader_instance_heap_free(inst, name_narrow);

    return result;
}

// Read manifest JSON files using the Windows driver interface
VkResult windows_read_manifest_from_d3d_adapters(const struct loader_instance* inst, struct loader_string_list* search_paths,
                                                 const wchar_t* value_name) {
    VkResult result = VK_INCOMPLETE;
    LoaderEnumAdapters2 adapters = {.adapter_count = 0, .adapters = NULL};
    LoaderQueryRegistryInfo* full_info = NULL;
    size_t full_info_size = 0;

    HMODULE gdi32_dll = GetModuleHandle("gdi32.dll");
    if (gdi32_dll == NULL) {
        result = VK_ERROR_INCOMPATIBLE_DRIVER;
        goto out;
    }

    PFN_LoaderEnumAdapters2 fpLoaderEnumAdapters2 =
        (PFN_LoaderEnumAdapters2)(void*)GetProcAddress(gdi32_dll, "D3DKMTEnumAdapters2");
    PFN_LoaderQueryAdapterInfo fpLoaderQueryAdapterInfo =
        (PFN_LoaderQueryAdapterInfo)(void*)GetProcAddress(gdi32_dll, "D3DKMTQueryAdapterInfo");
    if (fpLoaderEnumAdapters2 == NULL || fpLoaderQueryAdapterInfo == NULL) {
        result = VK_ERROR_INCOMPATIBLE_DRIVER;
        goto out;
    }

    // Get all of the adapters
    NTSTATUS status = fpLoaderEnumAdapters2(&adapters);
    if (status == STATUS_SUCCESS && adapters.adapter_count > 0) {
        adapters.adapters = loader_instance_heap_calloc(inst, sizeof(*adapters.adapters) * adapters.adapter_count,
                                                        VK_SYSTEM_ALLOCATION_SCOPE_COMMAND);
        if (adapters.adapters == NULL) {
            goto out;
        }
        status = fpLoaderEnumAdapters2(&adapters);
    }
    if (status != STATUS_SUCCESS) {
        goto out;
    }

    // If that worked, we need to get the manifest file(s) for each adapter
    for (ULONG i = 0; i < adapters.adapter_count; ++i) {
        // The first query should just check if the field exists and how big it is
        LoaderQueryRegistryInfo filename_info = {
            .query_type = LOADER_QUERY_REGISTRY_ADAPTER_KEY,
            .query_flags =
                {
                    .translate_path = true,
                },
            .value_type = REG_MULTI_SZ,
            .physical_adapter_index = 0,
        };
        size_t value_name_size = wcslen(value_name);
        wcsncpy_s(filename_info.value_name, MAX_PATH, value_name, value_name_size);
        LoaderQueryAdapterInfo query_info;
        query_info.handle = adapters.adapters[i].handle;
        query_info.type = LOADER_QUERY_TYPE_REGISTRY;
        query_info.private_data = &filename_info;
        query_info.private_data_size = sizeof(filename_info);
        status = fpLoaderQueryAdapterInfo(&query_info);

        // This error indicates that the type didn't match, so we'll try a REG_SZ
        if (status != STATUS_SUCCESS) {
            filename_info.value_type = REG_SZ;
            status = fpLoaderQueryAdapterInfo(&query_info);
        }

        if (status != STATUS_SUCCESS || filename_info.status != LOADER_QUERY_REGISTRY_STATUS_BUFFER_OVERFLOW) {
            continue;
        }

        // full_info may still hold the previous adapter's query, so always start it from this adapter's header
        bool needs_copy = true;
        while (status == STATUS_SUCCESS &&
               ((LoaderQueryRegistryInfo*)query_info.private_data)->status == LOADER_QUERY_REGISTRY_STATUS_BUFFER_OVERFLOW) {
            size_t full_size = sizeof(LoaderQueryRegistryInfo) + filename_info.output_value_size;
            void* buffer =
                loader_instance_heap_realloc(inst, full_info, full_info_size, full_size, VK_SYSTEM_ALLOCATION_SCOPE_COMMAND);
            if (buffer == NULL) {
                result = VK_ERROR_OUT_OF_HOST_MEMORY;
                goto out;
            }
            full_info = buffer;
            full_info_size = full_size;

            if (needs_copy) {
                memcpy(full_info, &filename_info, sizeof(LoaderQueryRegistryInfo));
                needs_copy = false;
            }
            query_info.private_data = full_info;
            query_info.private_data_size = (UINT)full_info_size;
            status = fpLoaderQueryAdapterInfo(&query_info);
        }

        if (status != STATUS_SUCCESS || full_info->status != LOADER_QUERY_REGISTRY_STATUS_SUCCESS) {
            goto out;
        }

        // Zero size adapter, skip it.
        if (full_info->output_value_size == 0) {
            continue;
        }

        // Add the string to the output list
        uint32_t previous_search_paths_count = search_paths->count;
        VkResult add_json_res = windows_add_json_entry(inst, search_paths, L"EnumAdapters", full_info->value_type,
                                                       full_info->output_string, full_info->output_value_size);
        if (add_json_res == VK_ERROR_OUT_OF_HOST_MEMORY) {
            result = add_json_res;
            goto out;
        } else if (search_paths->count > previous_search_paths_count) {
            result = VK_SUCCESS;
        }
    }

out:
    loader_instance_heap_free(inst, full_info);
    loader_instance_heap_free(inst, adapters.adapters);

    return result;
}

// Look for data files in the registry.
VkResult windows_read_data_files_in_registry(const struct loader_instance* inst, enum loader_data_files_type data_file_type,
                                             bool warn_if_not_present, wchar_t* registry_location,
                                             struct loader_string_list* out_files) {
    VkResult vk_result = VK_SUCCESS;
    struct loader_string_list search_paths = {0};
    uint32_t log_target_flag = 0;

    if (data_file_type == LOADER_DATA_FILE_MANIFEST_DRIVER) {
        log_target_flag = VULKAN_LOADER_DRIVER_BIT;
        loader_log_wide(inst, log_target_flag, 0, L"Checking for Driver Manifest files in Registry at %ls\\%ls",
                        DEFAULT_VK_REGISTRY_HIVE_STR, registry_location);
    } else {
        log_target_flag = VULKAN_LOADER_LAYER_BIT;
        loader_log_wide(inst, log_target_flag, 0, L"Checking for Layer Manifest files in Registry at %ls\\%ls",
                        DEFAULT_VK_REGISTRY_HIVE_STR, registry_location);
    }

    // These calls look at the PNP/Device section of the registry.
    VkResult regHKR_result = VK_SUCCESS;
    if (!wcsncmp(registry_location, VK_DRIVERS_INFO_REGISTRY_LOC, sizeof(VK_DRIVERS_INFO_REGISTRY_LOC) / sizeof(wchar_t))) {
        // If we're looking for drivers we need to try enumerating adapters
        regHKR_result = windows_read_manifest_from_d3d_adapters(inst, &search_paths, LoaderPnpDriverRegistry());
        if (regHKR_result == VK_INCOMPLETE) {
            regHKR_result = windows_get_device_registry_files(inst, log_target_flag, &search_paths, LoaderPnpDriverRegistry());
        }
    } else if (!wcsncmp(registry_location, VK_ELAYERS_INFO_REGISTRY_LOC, sizeof(VK_ELAYERS_INFO_REGISTRY_LOC) / sizeof(wchar_t))) {
        regHKR_result = windows_read_manifest_from_d3d_adapters(inst, &search_paths, LoaderPnpELayerRegistry());
        if (regHKR_result == VK_INCOMPLETE) {
            regHKR_result = windows_get_device_registry_files(inst, log_target_flag, &search_paths, LoaderPnpELayerRegistry());
        }
    } else if (!wcsncmp(registry_location, VK_ILAYERS_INFO_REGISTRY_LOC, sizeof(VK_ILAYERS_INFO_REGISTRY_LOC) / sizeof(wchar_t))) {
        regHKR_result = windows_read_manifest_from_d3d_adapters(inst, &search_paths, LoaderPnpILayerRegistry());
        if (regHKR_result == VK_INCOMPLETE) {
            regHKR_result = windows_get_device_registry_files(inst, log_target_flag, &search_paths, LoaderPnpILayerRegistry());
        }
    }

    if (regHKR_result == VK_ERROR_OUT_OF_HOST_MEMORY) {
        vk_result = VK_ERROR_OUT_OF_HOST_MEMORY;
        goto out;
    }

    // This call looks into the Khronos non-device specific section of the registry for layer files.
    bool use_secondary_hive = (data_file_type != LOADER_DATA_FILE_MANIFEST_DRIVER) && (!is_high_integrity());
    VkResult reg_result = windows_get_registry_files(inst, registry_location, use_secondary_hive, &search_paths);
    if (reg_result == VK_ERROR_OUT_OF_HOST_MEMORY) {
        vk_result = VK_ERROR_OUT_OF_HOST_MEMORY;
        goto out;
    }

    if ((VK_SUCCESS != reg_result && VK_SUCCESS != regHKR_result) || search_paths.count == 0) {
        if (data_file_type == LOADER_DATA_FILE_MANIFEST_DRIVER) {
            loader_log(inst, VULKAN_LOADER_ERROR_BIT | log_target_flag, 0,
                       "windows_read_data_files_in_registry: Registry lookup failed to get ICD manifest files.  Possibly missing "
                       "Vulkan driver?");
            vk_result = VK_ERROR_INCOMPATIBLE_DRIVER;
        } else {
            if (warn_if_not_present) {
                if (data_file_type == LOADER_DATA_FILE_MANIFEST_IMPLICIT_LAYER ||
                    data_file_type == LOADER_DATA_FILE_MANIFEST_EXPLICIT_LAYER) {
                    // This is only a warning for layers
                    loader_log(inst, VULKAN_LOADER_WARN_BIT | log_target_flag, 0,
                               "windows_read_data_files_in_registry: Registry lookup failed to get layer manifest files.");
                } else {
                    // This is only a warning for general data files
                    loader_log(inst, VULKAN_LOADER_WARN_BIT | log_target_flag, 0,
                               "windows_read_data_files_in_registry: Registry lookup failed to get data files.");
                }
            }
            // Return success for now since it's not critical for layers
            vk_result = VK_SUCCESS;
        }
        goto out;
    }

    // Now, parse the paths and add any manifest files found in them.
    vk_result = add_data_files(inst, &search_paths, out_files);

out:

    free_string_list(inst, &search_paths);

    return vk_result;
}

VkResult enumerate_adapter_physical_devices(struct loader_instance* inst, struct loader_icd_term* icd_term, LUID luid,
                                            uint32_t* icd_phys_devs_array_count,
                                            struct loader_icd_physical_devices* icd_phys_devs_array) {
    uint32_t count = 0;
    VkResult res = VK_SUCCESS;

    // Take a pointer to the last element of icd_phys_devs_array to simplify usage
    struct loader_icd_physical_devices* next_icd_phys_devs = &icd_phys_devs_array[*icd_phys_devs_array_count];

    // Get the actual physical devices. On VK_INCOMPLETE the driver sets count to the number of handles it wrote, which is the
    // size of the array passed in, so the count is queried again at the start of every pass.
    do {
        res = icd_term->scanned_icd->EnumerateAdapterPhysicalDevices(icd_term->instance, luid, &count, NULL);
        // As the driver should return the count in the first call, making sure we don't call realloc with a size of zero.
        if (res != VK_SUCCESS || 0 == count) {
            // VK_ERROR_INCOMPATIBLE_DRIVER and VK_ERROR_INITIALIZATION_FAILED mean this driver doesn't support the adapter
            if (res != VK_SUCCESS && res != VK_ERROR_OUT_OF_HOST_MEMORY && res != VK_ERROR_INCOMPATIBLE_DRIVER &&
                res != VK_ERROR_INITIALIZATION_FAILED) {
                loader_log(inst, VULKAN_LOADER_WARN_BIT, 0,
                           "Failed to convert DXGI adapter into Vulkan physical device with unexpected error code: %d", res);
            }
            loader_instance_heap_free(inst, next_icd_phys_devs->physical_devices);
            next_icd_phys_devs->physical_devices = NULL;
            // Unless OUT_OF_HOST_MEMORY occurs, only return VK_SUCCESS
            return res == VK_ERROR_OUT_OF_HOST_MEMORY ? res : VK_SUCCESS;
        }

        void* new_ptr = loader_instance_heap_realloc(inst, next_icd_phys_devs->physical_devices,
                                                     next_icd_phys_devs->device_count * sizeof(VkPhysicalDevice),
                                                     count * sizeof(VkPhysicalDevice), VK_SYSTEM_ALLOCATION_SCOPE_COMMAND);
        if (new_ptr == NULL) {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        next_icd_phys_devs->physical_devices = new_ptr;
        next_icd_phys_devs->device_count = count;
    } while ((res = icd_term->scanned_icd->EnumerateAdapterPhysicalDevices(icd_term->instance, luid, &count,
                                                                           next_icd_phys_devs->physical_devices)) == VK_INCOMPLETE);

    if (res != VK_SUCCESS) {
        loader_instance_heap_free(inst, next_icd_phys_devs->physical_devices);
        next_icd_phys_devs->physical_devices = NULL;
        // Unless OUT_OF_HOST_MEMORY occurs, only return VK_SUCCESS
        if (res != VK_ERROR_OUT_OF_HOST_MEMORY) {
            res = VK_SUCCESS;
            loader_log(inst, VULKAN_LOADER_WARN_BIT, 0, "Failed to convert DXGI adapter into Vulkan physical device");
        }
        return res;
    }

    // Because the loader calls EnumerateAdapterPhysicalDevices on all drivers with each DXGI Adapter, if there are multiple drivers
    // that share a luid the physical device will get queried multiple times. We can prevent that by not adding them if the
    // enumerated physical devices have already been added.
    bool already_enumerated = false;
    for (uint32_t j = 0; j < *icd_phys_devs_array_count; j++) {
        if (count == icd_phys_devs_array[j].device_count) {
            bool matches = true;
            for (uint32_t k = 0; k < icd_phys_devs_array[j].device_count; k++) {
                if (icd_phys_devs_array[j].physical_devices[k] != next_icd_phys_devs->physical_devices[k]) {
                    matches = false;
                    break;
                }
            }
            if (matches) {
                already_enumerated = true;
            }
        }
    }
    if (!already_enumerated) {
        next_icd_phys_devs->device_count = count;
        next_icd_phys_devs->icd_term = icd_term;
        next_icd_phys_devs->windows_adapter_luid = luid;
        (*icd_phys_devs_array_count)++;
    } else {
        // Avoid memory leak in case of the already_enumerated hitting true
        // at the last enumerate_adapter_physical_devices call in the outer loop
        loader_instance_heap_free(inst, next_icd_phys_devs->physical_devices);
        next_icd_phys_devs->physical_devices = NULL;
    }

    return VK_SUCCESS;
}

// Whenever there are multiple drivers for the same hardware and one of the drivers is an implementation layered on top of another
// API (such as the Dozen driver which converts vulkan to Dx12), we want to make sure the layered driver appears after the 'native'
// driver. This function iterates over all physical devices and make sure any with matching LUID's are sorted such that drivers with
// a underlyingAPI of VK_LAYERED_DRIVER_UNDERLYING_API_D3D12_MSFT are ordered after drivers without it.
void sort_physical_devices_with_same_luid(struct loader_instance* inst, uint32_t icd_phys_devs_array_count,
                                          struct loader_icd_physical_devices* icd_phys_devs_array) {
    bool app_is_vulkan_1_1 = loader_check_version_meets_required(LOADER_VERSION_1_1_0, inst->app_api_version);

    for (uint32_t i = 0; icd_phys_devs_array_count > 1 && i < icd_phys_devs_array_count - 1; i++) {
        for (uint32_t j = i + 1; j < icd_phys_devs_array_count; j++) {
            // Only want to reorder physical devices if their ICD's LUID's match
            if ((icd_phys_devs_array[i].windows_adapter_luid.HighPart != icd_phys_devs_array[j].windows_adapter_luid.HighPart) ||
                (icd_phys_devs_array[i].windows_adapter_luid.LowPart != icd_phys_devs_array[j].windows_adapter_luid.LowPart)) {
                continue;
            }

            VkLayeredDriverUnderlyingApiMSFT underlyingAPI = VK_LAYERED_DRIVER_UNDERLYING_API_NONE_MSFT;
            VkPhysicalDeviceLayeredDriverPropertiesMSFT layered_driver_properties_msft = {0};
            layered_driver_properties_msft.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LAYERED_DRIVER_PROPERTIES_MSFT;
            VkPhysicalDeviceProperties2 props2 = {0};
            props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            props2.pNext = (void*)&layered_driver_properties_msft;

            // Because there may be multiple physical devices associated with each ICD, we need to check each physical device
            // whether it is layered
            for (uint32_t k = 0; k < icd_phys_devs_array[i].device_count; k++) {
                VkPhysicalDeviceProperties dev_props = {0};
                icd_phys_devs_array[i].icd_term->dispatch.GetPhysicalDeviceProperties(icd_phys_devs_array[i].physical_devices[k],
                                                                                      &dev_props);

                bool device_is_1_1_capable =
                    loader_check_version_meets_required(LOADER_VERSION_1_1_0, loader_make_version(dev_props.apiVersion));

                PFN_vkGetPhysicalDeviceProperties2 GetPhysDevProps2 = NULL;
                if (app_is_vulkan_1_1 && device_is_1_1_capable) {
                    GetPhysDevProps2 = icd_phys_devs_array[i].icd_term->dispatch.GetPhysicalDeviceProperties2;
                } else {
                    GetPhysDevProps2 = (PFN_vkGetPhysicalDeviceProperties2)icd_phys_devs_array[i]
                                           .icd_term->dispatch.GetPhysicalDeviceProperties2KHR;
                }
                if (GetPhysDevProps2) {
                    GetPhysDevProps2(icd_phys_devs_array[i].physical_devices[k], &props2);
                    if (layered_driver_properties_msft.underlyingAPI != VK_LAYERED_DRIVER_UNDERLYING_API_NONE_MSFT) {
                        underlyingAPI = layered_driver_properties_msft.underlyingAPI;
                        break;
                    }
                }
            }
            if (underlyingAPI == VK_LAYERED_DRIVER_UNDERLYING_API_D3D12_MSFT) {
                struct loader_icd_physical_devices swap_icd = icd_phys_devs_array[i];
                icd_phys_devs_array[i] = icd_phys_devs_array[j];
                icd_phys_devs_array[j] = swap_icd;
            }
        }
    }
}

// This function allocates icd_phys_devs_array which must be freed by the caller if not null
VkResult windows_read_sorted_physical_devices(struct loader_instance* inst, uint32_t* icd_phys_devs_array_count,
                                              struct loader_icd_physical_devices** icd_phys_devs_array) {
    VkResult res = VK_SUCCESS;

    uint32_t icd_phys_devs_array_size = 0;
    struct loader_icd_term* icd_term = NULL;
    IDXGIFactory6* dxgi_factory = NULL;
    HRESULT hres = fpCreateDXGIFactory1(&IID_IDXGIFactory6, (void**)&dxgi_factory);
    if (hres != S_OK) {
        loader_log(inst, VULKAN_LOADER_INFO_BIT, 0, "Failed to create DXGI factory 6. Physical devices will not be sorted");
        goto out;
    }
    icd_phys_devs_array_size = 16;
    *icd_phys_devs_array = loader_instance_heap_calloc(inst, icd_phys_devs_array_size * sizeof(struct loader_icd_physical_devices),
                                                       VK_SYSTEM_ALLOCATION_SCOPE_COMMAND);
    if (*icd_phys_devs_array == NULL) {
        res = VK_ERROR_OUT_OF_HOST_MEMORY;
        goto out;
    }

    for (uint32_t i = 0;; ++i) {
        IDXGIAdapter1* adapter;
        hres = dxgi_factory->lpVtbl->EnumAdapterByGpuPreference(dxgi_factory, i, DXGI_GPU_PREFERENCE_UNSPECIFIED,
                                                                &IID_IDXGIAdapter1, (void**)&adapter);
        if (hres == DXGI_ERROR_NOT_FOUND) {
            break;  // No more adapters
        } else if (hres != S_OK) {
            loader_log(inst, VULKAN_LOADER_WARN_BIT, 0,
                       "Failed to enumerate adapters by GPU preference at index %u. This adapter will not be sorted", i);
            break;
        }

        DXGI_ADAPTER_DESC1 description;
        hres = adapter->lpVtbl->GetDesc1(adapter, &description);
        if (hres != S_OK) {
            loader_log(inst, VULKAN_LOADER_WARN_BIT, 0, "Failed to get adapter LUID index %u. This adapter will not be sorted", i);
            adapter->lpVtbl->Release(adapter);
            continue;
        }

        icd_term = inst->icd_terms;
        while (NULL != icd_term) {
            // This is the new behavior, which cannot be run unless the ICD provides EnumerateAdapterPhysicalDevices
            if (icd_term->scanned_icd->EnumerateAdapterPhysicalDevices == NULL) {
                icd_term = icd_term->next;
                continue;
            }

            if (icd_phys_devs_array_size <= *icd_phys_devs_array_count) {
                uint32_t old_size = icd_phys_devs_array_size * sizeof(struct loader_icd_physical_devices);
                void* new_ptr = loader_instance_heap_realloc(inst, *icd_phys_devs_array, old_size, 2 * old_size,
                                                             VK_SYSTEM_ALLOCATION_SCOPE_COMMAND);
                if (new_ptr == NULL) {
                    adapter->lpVtbl->Release(adapter);
                    res = VK_ERROR_OUT_OF_HOST_MEMORY;
                    goto out;
                }
                *icd_phys_devs_array = new_ptr;
                icd_phys_devs_array_size *= 2;
            }
            (*icd_phys_devs_array)[*icd_phys_devs_array_count].device_count = 0;
            (*icd_phys_devs_array)[*icd_phys_devs_array_count].physical_devices = NULL;

            res = enumerate_adapter_physical_devices(inst, icd_term, description.AdapterLuid, icd_phys_devs_array_count,
                                                     *icd_phys_devs_array);
            if (res == VK_ERROR_OUT_OF_HOST_MEMORY) {
                adapter->lpVtbl->Release(adapter);
                goto out;
            }
            icd_term = icd_term->next;
        }

        adapter->lpVtbl->Release(adapter);
    }

    sort_physical_devices_with_same_luid(inst, *icd_phys_devs_array_count, *icd_phys_devs_array);

out:
    if (NULL != dxgi_factory) {
        dxgi_factory->lpVtbl->Release(dxgi_factory);
    }
    if (*icd_phys_devs_array_count == 0 && *icd_phys_devs_array != NULL) {
        loader_instance_heap_free(inst, *icd_phys_devs_array);
        *icd_phys_devs_array = NULL;
    }
    return res;
}

VkLoaderFeatureFlags windows_initialize_dxgi(void) {
    VkLoaderFeatureFlags feature_flags = 0;
    IDXGIFactory6* dxgi_factory = NULL;
    HRESULT hres = fpCreateDXGIFactory1(&IID_IDXGIFactory6, (void**)&dxgi_factory);
    if (hres == S_OK) {
        feature_flags |= VK_LOADER_FEATURE_PHYSICAL_DEVICE_SORTING;
        dxgi_factory->lpVtbl->Release(dxgi_factory);
    }
    return feature_flags;
}

// Sort the VkPhysicalDevices that are part of the current group with the list passed in from the sorted list.
// Multiple groups could have devices out of the same sorted list, however, a single group's devices must all come
// from the same sorted list.
void windows_sort_devices_in_group(struct loader_instance* inst, struct VkPhysicalDeviceGroupProperties* group_props,
                                   struct loader_icd_physical_devices* icd_sorted_list) {
    uint32_t cur_index = 0;
    for (uint32_t dev = 0; dev < icd_sorted_list->device_count; ++dev) {
        for (uint32_t grp_dev = cur_index; grp_dev < group_props->physicalDeviceCount; ++grp_dev) {
            if (icd_sorted_list->physical_devices[dev] == group_props->physicalDevices[grp_dev]) {
                if (cur_index != grp_dev) {
                    VkPhysicalDevice swap_dev = group_props->physicalDevices[cur_index];
                    group_props->physicalDevices[cur_index] = group_props->physicalDevices[grp_dev];
                    group_props->physicalDevices[grp_dev] = swap_dev;
                }
                cur_index++;
                break;
            }
        }
    }
    if (cur_index == 0) {
        loader_log(inst, VULKAN_LOADER_WARN_BIT, 0,
                   "windows_sort_devices_in_group:  Never encountered a device in the sorted list group");
    }
}

// This function sorts an array in physical device groups based on the sorted physical device information
VkResult windows_sort_physical_device_groups(struct loader_instance* inst, const uint32_t group_count,
                                             struct loader_physical_device_group_term* sorted_group_term,
                                             const uint32_t sorted_device_count,
                                             struct loader_icd_physical_devices* sorted_phys_dev_array) {
    if (0 == group_count || NULL == sorted_group_term) {
        loader_log(inst, VULKAN_LOADER_WARN_BIT, 0,
                   "windows_sort_physical_device_groups: Called with invalid information (Group count %d, Sorted Info %p)",
                   group_count, sorted_group_term);
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    uint32_t new_index = 0;
    for (uint32_t icd = 0; icd < sorted_device_count; ++icd) {
        for (uint32_t dev = 0; dev < sorted_phys_dev_array[icd].device_count; ++dev) {
            // Find a group associated with a given device
            for (uint32_t group = new_index; group < group_count; ++group) {
                bool device_found = false;
                // Look for the current sorted device in a group and put it in the correct location if it isn't already
                for (uint32_t grp_dev = 0; grp_dev < sorted_group_term[group].group_props.physicalDeviceCount; ++grp_dev) {
                    if (sorted_group_term[group].group_props.physicalDevices[grp_dev] ==
                        sorted_phys_dev_array[icd].physical_devices[dev]) {
                        // First, sort devices inside of group to be in priority order
                        windows_sort_devices_in_group(inst, &sorted_group_term[group].group_props, &sorted_phys_dev_array[icd]);

                        // Second, move the group up in priority if it needs to be
                        if (new_index != group) {
                            struct loader_physical_device_group_term tmp = sorted_group_term[new_index];
                            sorted_group_term[new_index] = sorted_group_term[group];
                            sorted_group_term[group] = tmp;
                        }
                        device_found = true;
                        new_index++;
                        break;
                    }
                }
                if (device_found) {
                    break;
                }
            }
        }
    }
    return VK_SUCCESS;
}

char* windows_get_app_package_manifest_path(const struct loader_instance* inst, bool* oom) {
    *oom = false;
    // These functions are only available on Windows 8 and above, load them dynamically for compatibility with Windows 7
    typedef LONG(WINAPI * PFN_GetPackagesByPackageFamily)(PCWSTR, UINT32*, PWSTR*, UINT32*, WCHAR*);
    PFN_GetPackagesByPackageFamily fpGetPackagesByPackageFamily =
        (PFN_GetPackagesByPackageFamily)(void*)GetProcAddress(GetModuleHandle(TEXT("kernel32.dll")), "GetPackagesByPackageFamily");
    if (!fpGetPackagesByPackageFamily) {
        return NULL;
    }
    typedef LONG(WINAPI * PFN_GetPackagePathByFullName)(PCWSTR, UINT32*, PWSTR);
    PFN_GetPackagePathByFullName fpGetPackagePathByFullName =
        (PFN_GetPackagePathByFullName)(void*)GetProcAddress(GetModuleHandle(TEXT("kernel32.dll")), "GetPackagePathByFullName");
    if (!fpGetPackagePathByFullName) {
        return NULL;
    }

    UINT32 numPackages = 0, bufferLength = 0;
    // This literal string identifies the Microsoft-published OpenCL, OpenGL, and Vulkan Compatibility Pack, which contains
    // OpenGLOn12, OpenCLOn12, and VulkanOn12 (aka Dozen) mapping layers
    PCWSTR familyName = L"Microsoft.D3DMappingLayers_8wekyb3d8bbwe";
    if (ERROR_INSUFFICIENT_BUFFER != fpGetPackagesByPackageFamily(familyName, &numPackages, NULL, &bufferLength, NULL) ||
        numPackages == 0 || bufferLength == 0) {
        loader_log(inst, VULKAN_LOADER_INFO_BIT, 0,
                   "windows_get_app_package_manifest_path: Failed to find mapping layers packages by family name");
        return NULL;
    }

    char* ret = NULL;
    WCHAR* buffer = loader_instance_heap_calloc(inst, sizeof(WCHAR) * bufferLength, VK_SYSTEM_ALLOCATION_SCOPE_COMMAND);
    PWSTR* packages = loader_instance_heap_calloc(inst, sizeof(PWSTR) * numPackages, VK_SYSTEM_ALLOCATION_SCOPE_COMMAND);
    if (!buffer || !packages) {
        *oom = true;
        loader_log(inst, VULKAN_LOADER_ERROR_BIT, 0,
                   "windows_get_app_package_manifest_path: Failed to allocate memory for package names");
        goto cleanup;
    }

    if (ERROR_SUCCESS != fpGetPackagesByPackageFamily(familyName, &numPackages, packages, &bufferLength, buffer)) {
        loader_log(inst, VULKAN_LOADER_ERROR_BIT, 0,
                   "windows_get_app_package_manifest_path: Failed to mapping layers package full names");
        goto cleanup;
    }

    UINT32 pathLength = 0;
    WCHAR path[MAX_PATH];
    memset(path, 0, sizeof(path));
    if (ERROR_INSUFFICIENT_BUFFER != fpGetPackagePathByFullName(packages[0], &pathLength, NULL) || pathLength > MAX_PATH ||
        ERROR_SUCCESS != fpGetPackagePathByFullName(packages[0], &pathLength, path)) {
        loader_log(inst, VULKAN_LOADER_ERROR_BIT, 0,
                   "windows_get_app_package_manifest_path: Failed to get mapping layers package path");
        goto cleanup;
    }

    *oom = false;
    ret = loader_convert_wchar_to_char(inst, path, oom, VK_SYSTEM_ALLOCATION_SCOPE_COMMAND);
    if (*oom) {
        goto cleanup;
    }
    if (NULL == ret) {
        loader_log(inst, VULKAN_LOADER_ERROR_BIT, 0,
                   "windows_get_app_package_manifest_path: Failed to convert path from wide to narrow");
        goto cleanup;
    }

cleanup:
    loader_instance_heap_free(inst, buffer);
    loader_instance_heap_free(inst, packages);
    return ret;
}

VkResult get_settings_path_if_exists_in_registry_key(const struct loader_instance* inst, char** out_path, HKEY key) {
    VkResult result = VK_ERROR_INITIALIZATION_FAILED;

    char* name_narrow = NULL;
    size_t name_narrow_size = 0;
    *out_path = NULL;

    LONG rtn_value = ERROR_SUCCESS;
    for (DWORD idx = 0; rtn_value == ERROR_SUCCESS; idx++) {
        wchar_t name[MAX_STRING_SIZE] = {0};
        DWORD name_len = sizeof(name) / sizeof(wchar_t);
        DWORD value = 0;
        DWORD value_size = sizeof(value);
        rtn_value = RegEnumValueW(key, idx, name, &name_len, NULL, NULL, (LPBYTE)&value, &value_size);

        if (ERROR_SUCCESS != rtn_value) {
            break;
        }

        bool oom = false;
        name_narrow = loader_convert_wchar_to_char_realloc(inst, name, &oom, VK_SYSTEM_ALLOCATION_SCOPE_COMMAND, name_narrow,
                                                           &name_narrow_size);
        if (oom) {
            result = VK_ERROR_OUT_OF_HOST_MEMORY;
            goto out;
        }
        if (NULL == name_narrow) {
            loader_log_wide(inst, VULKAN_LOADER_DEBUG_BIT, 0,
                            L"get_settings_path_if_exists_in_registry_key: Failed to convert wchar_t* \"%ls\" to char*", name);
            goto out;
        }

        size_t start_of_path_filename = 0;
        if (name_narrow_size > 0) {
            // name_narrow_size is the size of the allocation including the null terminator
            for (size_t last_char = name_narrow_size - 1; last_char > 0; last_char--) {
                if (name_narrow[last_char] == '\\') {
                    start_of_path_filename = last_char + 1;
                    break;
                }
            }
        }
        if (strcmp(VK_LOADER_SETTINGS_FILENAME, &(name_narrow[start_of_path_filename])) == 0) {
            // Make sure the path exists first
            bool file_exists = loader_platform_file_exists(inst, name_narrow, &oom);
            if (oom) {
                result = VK_ERROR_OUT_OF_HOST_MEMORY;
                goto out;
            }
            if (!file_exists) {
                loader_log(
                    inst, VULKAN_LOADER_DEBUG_BIT, 0,
                    "Registry contained entry to vk_loader_settings.json but the corresponding file does not exist, ignoring");
                result = VK_ERROR_INITIALIZATION_FAILED;
                goto out;
            }

            *out_path = loader_instance_heap_calloc(inst, name_narrow_size + 1, VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
            if (*out_path == NULL) {
                result = VK_ERROR_OUT_OF_HOST_MEMORY;
                goto out;
            }
            loader_strncpy(*out_path, name_narrow_size + 1, name_narrow, name_narrow_size);
            (*out_path)[name_narrow_size] = '\0';
            result = VK_SUCCESS;
            break;
        }
    }

out:
    loader_instance_heap_free(inst, name_narrow);

    return result;
}

VkResult windows_get_loader_settings_file_path(const struct loader_instance* inst, char** out_path) {
    VkResult result = VK_SUCCESS;
    DWORD access_flags = KEY_QUERY_VALUE;
    LONG rtn_value = 0;
    HKEY key = NULL;
    *out_path = NULL;

    // Search in HKEY_CURRENT_USER first if we are running without admin privileges
    // Exit if a settings file was found.
    // Otherwise check in HKEY_LOCAL_MACHINE.

    if (!is_high_integrity()) {
        rtn_value = RegOpenKeyExW(HKEY_CURRENT_USER, VK_SETTINGS_INFO_REGISTRY_LOC, 0, access_flags, &key);
        if (ERROR_SUCCESS == rtn_value) {
            result = get_settings_path_if_exists_in_registry_key(inst, out_path, key);

            // Either we got OOM and *must* exit or we successfully found the settings file and can exit
            if (result == VK_ERROR_OUT_OF_HOST_MEMORY || result == VK_SUCCESS) {
                goto out;
            }
            RegCloseKey(key);
            key = NULL;
        }
    }

    rtn_value = RegOpenKeyExW(HKEY_LOCAL_MACHINE, VK_SETTINGS_INFO_REGISTRY_LOC, 0, access_flags, &key);
    if (ERROR_SUCCESS != rtn_value) {
        result = VK_ERROR_FEATURE_NOT_PRESENT;
        goto out;
    }

    result = get_settings_path_if_exists_in_registry_key(inst, out_path, key);
    if (result == VK_ERROR_OUT_OF_HOST_MEMORY) {
        goto out;
    }

out:
    if (NULL != key) {
        RegCloseKey(key);
    }

    return result;
}

// Windows has GetFullPathName which behaves similarly to realpath. Note that we call GetFullPathNameW after conversion to ensure
// that any unicode in the path is handled correctly, as we can't easily modify the local to utf-8 and call GetFullPathNameA
VkResult windows_normalize_path(const struct loader_instance* inst, char** passed_in_path) {
    VkResult res = VK_SUCCESS;
    wchar_t* path = NULL;

    bool oom = false;
    wchar_t* passed_in_path_wide = loader_convert_char_to_wchar(inst, *passed_in_path, &oom, VK_SYSTEM_ALLOCATION_SCOPE_COMMAND);
    if (oom) {
        res = VK_ERROR_OUT_OF_HOST_MEMORY;
        goto out;
    }
    if (NULL == passed_in_path_wide) {
        loader_log(inst, VULKAN_LOADER_DEBUG_BIT, 0, "normalize_path: Failed to convert char* \"%s\" to wchar_t*", *passed_in_path);
        res = VK_ERROR_INITIALIZATION_FAILED;
        goto out;
    }
    size_t path_len = wcslen(passed_in_path_wide) + 1;
    path = loader_instance_heap_calloc(inst, path_len * sizeof(wchar_t), VK_SYSTEM_ALLOCATION_SCOPE_COMMAND);
    if (NULL == path) {
        res = VK_ERROR_OUT_OF_HOST_MEMORY;
        goto out;
    }
    DWORD actual_len = GetFullPathNameW(passed_in_path_wide, (DWORD)path_len, path, NULL);
    if (actual_len == 0) {
        size_t last_error = (size_t)GetLastError();
        loader_log_wide(inst, VULKAN_LOADER_DEBUG_BIT, 0,
                        L"normalize_path: Call to GetFullPathNameW() failed with error code %zu when given the path %ls",
                        last_error, passed_in_path_wide);
        res = VK_ERROR_INITIALIZATION_FAILED;
        goto out;
    }

    // If path_len wasn't big enough, need to realloc and call again
    if (actual_len > path_len) {
        wchar_t* new_path = loader_instance_heap_realloc(inst, path, path_len * sizeof(wchar_t), (actual_len) * sizeof(wchar_t),
                                                         VK_SYSTEM_ALLOCATION_SCOPE_COMMAND);
        if (NULL == new_path) {
            loader_instance_heap_free(inst, path);
            path = NULL;
            res = VK_ERROR_OUT_OF_HOST_MEMORY;
            goto out;
        }
        path = new_path;
        path_len = actual_len;

        actual_len = GetFullPathNameW(passed_in_path_wide, (DWORD)path_len, path, NULL);
        if (actual_len == 0) {
            size_t last_error = (size_t)GetLastError();
            loader_log_wide(inst, VULKAN_LOADER_DEBUG_BIT, 0,
                            L"normalize_path: Call to GetFullPathNameW() failed with error code %zu when given the path %ls",
                            last_error, passed_in_path_wide);
            res = VK_ERROR_INITIALIZATION_FAILED;
            goto out;
            // actual_len doesn't include null terminator
        } else if (actual_len > path_len) {
            loader_log_wide(
                inst, VULKAN_LOADER_DEBUG_BIT, 0,
                L"normalize_path: Call to GetFullPathNameW() with too small of a buffer when given the path %ls after the "
                "initial call to GetFullPathNameW() failed for the same reason. Buffer size is %zu, actual size is %zu",
                passed_in_path_wide, path_len, (size_t)actual_len);
            res = VK_ERROR_INITIALIZATION_FAILED;
            goto out;
        }
    }

    char* converted_path = loader_convert_wchar_to_char(inst, path, &oom, VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
    if (oom) {
        res = VK_ERROR_OUT_OF_HOST_MEMORY;
        goto out;
    }
    if (NULL == converted_path) {
        loader_log_wide(inst, VULKAN_LOADER_DEBUG_BIT, 0, L"normalize_path: Failed to convert wchar_t* \"%ls\" to char*", path);
        res = VK_ERROR_INITIALIZATION_FAILED;
        goto out;
    }
    loader_instance_heap_free(inst, *passed_in_path);
    // Replace string pointed to by passed_in_path with the one given to us by GetFullPathNameW (after converting it to a char*)
    *passed_in_path = converted_path;

out:
    loader_instance_heap_free(inst, passed_in_path_wide);
    loader_instance_heap_free(inst, path);
    return res;
}

VkResult windows_get_library_path_of_dl_handle(const struct loader_instance* inst, loader_platform_dl_handle lib_handle,
                                               PFN_vkGetInstanceProcAddr gipa, char** out_path) {
    VkResult res = VK_SUCCESS;
    (void)gipa;
    size_t module_file_name_len = MAX_PATH;  // start with reasonably large buffer
    wchar_t* buffer_utf16 =
        (wchar_t*)loader_instance_heap_calloc(inst, module_file_name_len * sizeof(wchar_t), VK_SYSTEM_ALLOCATION_SCOPE_COMMAND);
    if (NULL == buffer_utf16) {
        res = VK_ERROR_OUT_OF_HOST_MEMORY;
        goto out;
    }
    DWORD ret = GetModuleFileNameW(lib_handle, buffer_utf16, (DWORD)module_file_name_len);
    if (ret == 0) {
        goto out;
    }
    while (GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
        size_t new_module_file_name_len = module_file_name_len * 2;
        wchar_t* new_buffer_utf16 =
            (wchar_t*)loader_instance_heap_realloc(inst, buffer_utf16, module_file_name_len * sizeof(wchar_t),
                                                   new_module_file_name_len * sizeof(wchar_t), VK_SYSTEM_ALLOCATION_SCOPE_COMMAND);
        if (NULL == new_buffer_utf16) {
            res = VK_ERROR_OUT_OF_HOST_MEMORY;
            goto out;
        }
        buffer_utf16 = new_buffer_utf16;
        module_file_name_len = new_module_file_name_len;

        ret = GetModuleFileNameW(lib_handle, buffer_utf16, (DWORD)module_file_name_len);
        if (ret == 0) {
            goto out;
        }
    }
    bool oom = false;
    char* buffer_utf8 = loader_convert_wchar_to_char(inst, buffer_utf16, &oom, VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
    if (oom) {
        res = VK_ERROR_OUT_OF_HOST_MEMORY;
        goto out;
    }
    if (NULL == buffer_utf8) {
        goto out;
    }

    // Successfully got the 'real' path to the library.
    *out_path = buffer_utf8;

out:
    loader_instance_heap_free(inst, buffer_utf16);
    return res;
}
#endif  // _WIN32
