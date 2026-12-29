/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

/*
 * Windows loader stub for a DL Streamer GStreamer plugin (DLL planting protection).
 *
 * GLib loads plugins with LoadLibraryW(<absolute path>), which resolves the plugin's static
 * imports with the default search order: exe dir, System32, Windows dir, the CURRENT DIRECTORY,
 * then PATH. A DLL named like one of the plugin's dependencies (openvino.dll, tbb12.dll, ...)
 * placed in the directory a pipeline is started from would be loaded in place of the real one,
 * before any plugin code runs. This cannot be fixed from inside such a plugin.
 *
 * So the DLL that GStreamer loads is this stub. Its only imports are kernel32, glib and
 * gstreamer, which are already loaded in any process that loads plugins, and it links the CRT
 * statically. GStreamer looks up gst_plugin_<name>_get_desc() right after loading it. The stub's
 * version of that function:
 *   1. removes the current directory from the process DLL search order with
 *      SetDllDirectoryW(L"") (PATH is kept, unlike SetDefaultDllDirectories()),
 *   2. loads the real plugin, DLS_STUB_IMPL_DLL in the parent directory of the stub, by absolute
 *      path with LOAD_WITH_ALTERED_SEARCH_PATH, so its dependencies are looked up next to it first,
 *   3. returns the descriptor of the real plugin, so its name, version and plugin_init are used.
 *
 * SetDllDirectoryW() is process-wide. OpenVINO's shared-object loader does the same before it
 * loads its device plugins. If the host application has already set a DLL directory, the current
 * directory is already excluded and that setting is left untouched.
 */

#include <gst/gst.h>

#include <windows.h>

#ifndef DLS_STUB_PLUGIN_NAME
#error DLS_STUB_PLUGIN_NAME must be defined
#endif
#ifndef DLS_STUB_IMPL_DLL
#error DLS_STUB_IMPL_DLL must be defined
#endif

#define DLS_STR_(x) #x
#define DLS_STR(x) DLS_STR_(x)
#define DLS_WSTR_(x) L##x
#define DLS_WSTR(x) DLS_WSTR_(x)
#define DLS_GET_DESC_SYMBOL G_PASTE(G_PASTE(gst_plugin_, DLS_STUB_PLUGIN_NAME), _get_desc)

typedef const GstPluginDesc *(*GetDescFunc)(void);

static INIT_ONCE g_init_once = INIT_ONCE_STATIC_INIT;
static const GstPluginDesc *g_impl_desc;
static wchar_t g_impl_path[MAX_PATH * 4];
static gchar *g_error;

static void exclude_current_directory_from_dll_search(void) {
    /* GetDllDirectoryW() cannot distinguish "not set" from "set to empty"; both mean nothing to
     * preserve. A non-empty value already replaces the current directory in the search order. */
    if (GetDllDirectoryW(0, NULL) <= 1)
        SetDllDirectoryW(L"");
}

/* Sets g_impl_path to DLS_STUB_IMPL_DLL in the parent directory of this stub. */
static BOOL resolve_impl_path(void) {
    HMODULE self = NULL;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)&resolve_impl_path, &self))
        return FALSE;
    const DWORD size = G_N_ELEMENTS(g_impl_path);
    DWORD len = GetModuleFileNameW(self, g_impl_path, size);
    if (len == 0 || len >= size)
        return FALSE;
    /* Strip the file name, then the plugin directory. */
    for (int i = 0; i < 2; ++i) {
        wchar_t *sep = wcsrchr(g_impl_path, L'\\');
        if (!sep)
            return FALSE;
        *sep = L'\0';
    }
    return wcscat_s(g_impl_path, size, L"\\" DLS_WSTR(DLS_STUB_IMPL_DLL)) == 0;
}

static gchar *impl_path_utf8(void) {
    gchar *path = g_utf16_to_utf8((const gunichar2 *)g_impl_path, -1, NULL, NULL, NULL);
    return path ? path : g_strdup(DLS_STUB_IMPL_DLL);
}

static BOOL CALLBACK load_impl(PINIT_ONCE once, PVOID param, PVOID *context) {
    (void)once;
    (void)param;
    (void)context;

    exclude_current_directory_from_dll_search();

    if (!resolve_impl_path()) {
        g_error = g_strdup("could not determine the location of " DLS_STUB_IMPL_DLL);
        return TRUE;
    }
    /* An absolute path with LOAD_WITH_ALTERED_SEARCH_PATH: the implementation's own directory is
     * searched first for its dependencies, the current directory not at all (see above). The
     * implementation stays loaded for the lifetime of the process, like any plugin. */
    HMODULE impl = LoadLibraryExW(g_impl_path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!impl) {
        DWORD code = GetLastError();
        gchar *path = impl_path_utf8();
        g_error = g_strdup_printf("failed to load %s (error %lu)", path, (unsigned long)code);
        g_free(path);
        return TRUE;
    }
    GetDescFunc get_desc = (GetDescFunc)(void *)GetProcAddress(impl, DLS_STR(DLS_GET_DESC_SYMBOL));
    if (!get_desc) {
        gchar *path = impl_path_utf8();
        g_error = g_strdup_printf("%s does not export %s", path, DLS_STR(DLS_GET_DESC_SYMBOL));
        g_free(path);
        return TRUE;
    }
    g_impl_desc = get_desc();
    return TRUE;
}

/* GStreamer dereferences the descriptor unconditionally, so a failure to load the implementation
 * is reported through this one: its plugin_init logs the reason and fails. */
static gboolean report_load_failure(GstPlugin *plugin) {
    (void)plugin;
    g_warning("Failed to load DL Streamer plugin '%s': %s", DLS_STR(DLS_STUB_PLUGIN_NAME), g_error);
    return FALSE;
}

static const GstPluginDesc g_failure_desc = {GST_VERSION_MAJOR,
                                             GST_VERSION_MINOR,
                                             DLS_STR(DLS_STUB_PLUGIN_NAME),
                                             "DL Streamer plugin (failed to load its implementation)",
                                             report_load_failure,
                                             PLUGIN_VERSION,
                                             PLUGIN_LICENSE,
                                             PACKAGE,
                                             PACKAGE_NAME,
                                             GST_PACKAGE_ORIGIN,
                                             NULL,
                                             {NULL}};

__declspec(dllexport) const GstPluginDesc *DLS_GET_DESC_SYMBOL(void) {
    InitOnceExecuteOnce(&g_init_once, load_impl, NULL, NULL);
    return g_impl_desc ? g_impl_desc : &g_failure_desc;
}
