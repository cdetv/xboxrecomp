/**
 * D3DCompile, D3DPreprocess and D3DCreateBlob on native Linux (N3.9 step
 * 3d): the GPU renderer's run-time HLSL compiler, on vkd3d-shader's plain C
 * API.
 *
 * The renderer compiles its shaders at run time (combiner setups, vertex
 * programs from NV2A microcode, the filter chain) with D3DCompile, as on
 * Windows. DXVK-native's <d3dcompiler.h> declares D3DCompile but nothing
 * defines it; vkd3d-utils does, but with Windows' calling convention on
 * x86-64 (vkd3d_windows.h makes WINAPI ms_abi) and its own copies of the
 * blob types, which cannot share a file with DXVK's. So this file defines
 * the two functions with DXVK's declarations and calls vkd3d_shader_compile
 * (HLSL to DXBC), with a blob of its own: one library to ship
 * (libvkd3d-shader), no ms_abi crossing.
 *
 * What the renderer passes is all that is taken: no macros, no include
 * handler (E_NOTIMPL for either, said once). The flags D3DCompile takes
 * that vkd3d-shader has options for are passed on (matrix packing,
 * backwards compatibility); optimisation levels and IEEE strictness have no
 * meaning there and are dropped. Warnings come back in the error blob on
 * success too, as from Windows' compiler. Thread safe: vkd3d_shader_compile
 * keeps no state between calls, and the renderer compiles on several
 * threads.
 *
 * Built only on Linux with XBOXRECOMP_DXVK (src/kernel/CMakeLists.txt).
 */
#if defined(XBOX_D3D11) && !defined(_WIN32)

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host_d3d11.h"     /* DXVK-native's d3dcompiler.h (+ our Win32 layer) */
#include <vkd3d_shader.h>

#ifndef E_NOTIMPL
#define E_NOTIMPL ((HRESULT)0x80004001L)
#endif
#ifndef E_NOINTERFACE
#define E_NOINTERFACE ((HRESULT)0x80004002L)
#endif
#ifndef E_POINTER
#define E_POINTER ((HRESULT)0x80004003L)
#endif
#ifndef E_FAIL
#define E_FAIL ((HRESULT)0x80004005L)
#endif
#ifndef E_OUTOFMEMORY
#define E_OUTOFMEMORY ((HRESULT)0x8007000EL)
#endif
#ifndef D3DCOMPILE_PACK_MATRIX_ROW_MAJOR
#define D3DCOMPILE_PACK_MATRIX_ROW_MAJOR (1u << 3)
#endif
#ifndef D3DCOMPILE_PACK_MATRIX_COLUMN_MAJOR
#define D3DCOMPILE_PACK_MATRIX_COLUMN_MAJOR (1u << 4)
#endif
#ifndef D3DCOMPILE_ENABLE_BACKWARDS_COMPATIBILITY
#define D3DCOMPILE_ENABLE_BACKWARDS_COMPATIBILITY (1u << 12)
#endif

/* ---- the blob ----------------------------------------------------------- */

typedef struct {
    ID3D10Blob iface;                   /* first: the COM pointer is the object */
    LONG       ref;
    SIZE_T     size;
    void      *data;
} Blob;

static HRESULT STDMETHODCALLTYPE blob_query(ID3D10Blob *This, REFIID riid, void **out)
{
    if (!out)
        return E_POINTER;
    if (riid && (!memcmp(riid, &IID_ID3D10Blob, sizeof(GUID))
                 || !memcmp(riid, &IID_IUnknown, sizeof(GUID)))) {
        This->lpVtbl->AddRef(This);
        *out = This;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE blob_addref(ID3D10Blob *This)
{
    return (ULONG)__atomic_add_fetch(&((Blob *)This)->ref, 1, __ATOMIC_SEQ_CST);
}

static ULONG STDMETHODCALLTYPE blob_release(ID3D10Blob *This)
{
    Blob *b = (Blob *)This;
    LONG n = __atomic_sub_fetch(&b->ref, 1, __ATOMIC_SEQ_CST);
    if (!n) {
        free(b->data);
        free(b);
    }
    return (ULONG)n;
}

static void *STDMETHODCALLTYPE blob_pointer(ID3D10Blob *This)
{
    return ((Blob *)This)->data;
}

static SIZE_T STDMETHODCALLTYPE blob_size(ID3D10Blob *This)
{
    return ((Blob *)This)->size;
}

static const ID3D10BlobVtbl s_blob_vtbl = {
    blob_query, blob_addref, blob_release, blob_pointer, blob_size
};

HRESULT WINAPI D3DCreateBlob(SIZE_T size, ID3DBlob **blob)
{
    Blob *b;

    if (!blob)
        return E_POINTER;
    *blob = NULL;
    b = (Blob *)calloc(1, sizeof *b);
    if (!b)
        return E_OUTOFMEMORY;
    /* A zero-sized blob still has a buffer to point at. */
    b->data = calloc(1, size ? size : 1);
    if (!b->data) {
        free(b);
        return E_OUTOFMEMORY;
    }
    b->iface.lpVtbl = (ID3D10BlobVtbl *)&s_blob_vtbl;
    b->ref = 1;
    b->size = size;
    *blob = &b->iface;
    return S_OK;
}

static ID3DBlob *blob_of(const void *data, size_t size)
{
    ID3DBlob *b = NULL;
    if (FAILED(D3DCreateBlob((SIZE_T)size, &b)))
        return NULL;
    if (size)
        memcpy(ID3D10Blob_GetBufferPointer(b), data, size);
    return b;
}

/* ---- D3DCompile --------------------------------------------------------- */

/* Shader model 1-3 profiles ("vs_3_0", "ps_2_0") are D3D bytecode; 4 and up
 * ("vs_5_0", "ps_4_0_level_9_3") DXBC. */
static enum vkd3d_shader_target_type target_type(const char *profile)
{
    const char *u = strchr(profile, '_');
    return u && u[1] >= '1' && u[1] <= '3' ? VKD3D_SHADER_TARGET_D3D_BYTECODE
                                            : VKD3D_SHADER_TARGET_DXBC_TPF;
}

HRESULT WINAPI D3DCompile(const void *data, SIZE_T data_size, const char *filename,
        const D3D_SHADER_MACRO *defines, ID3DInclude *include, const char *entrypoint,
        const char *target, UINT sflags, UINT eflags, ID3DBlob **shader,
        ID3DBlob **error_messages)
{
    static int said_unsupported;
    struct vkd3d_shader_compile_option opts[4];
    struct vkd3d_shader_hlsl_source_info hlsl;
    struct vkd3d_shader_compile_info info;
    struct vkd3d_shader_code out;
    unsigned int n = 0;
    char *messages = NULL;
    int ret;

    (void)eflags;
    if (shader)
        *shader = NULL;
    if (error_messages)
        *error_messages = NULL;
    if (!data || !entrypoint || !target || !shader)
        return E_INVALIDARG;
    if ((defines && defines[0].Name) || include) {
        if (!__atomic_exchange_n(&said_unsupported, 1, __ATOMIC_SEQ_CST))
            fprintf(stderr, "[GPU] D3DCompile (vkd3d-shader): macros / an include"
                    " handler are not supported here (%s)\n",
                    filename ? filename : "?");
        return E_NOTIMPL;
    }

    opts[n].name = VKD3D_SHADER_COMPILE_OPTION_API_VERSION;
    opts[n++].value = VKD3D_SHADER_API_VERSION_2_1;
    if (sflags & (D3DCOMPILE_PACK_MATRIX_ROW_MAJOR | D3DCOMPILE_PACK_MATRIX_COLUMN_MAJOR)) {
        opts[n].name = VKD3D_SHADER_COMPILE_OPTION_PACK_MATRIX_ORDER;
        opts[n++].value = sflags & D3DCOMPILE_PACK_MATRIX_ROW_MAJOR
                          ? VKD3D_SHADER_COMPILE_OPTION_PACK_MATRIX_ROW_MAJOR
                          : VKD3D_SHADER_COMPILE_OPTION_PACK_MATRIX_COLUMN_MAJOR;
    }
    if (sflags & D3DCOMPILE_ENABLE_BACKWARDS_COMPATIBILITY) {
        opts[n].name = VKD3D_SHADER_COMPILE_OPTION_BACKWARD_COMPATIBILITY;
        opts[n++].value = VKD3D_SHADER_COMPILE_OPTION_BACKCOMPAT_MAP_SEMANTIC_NAMES;
    }

    memset(&hlsl, 0, sizeof hlsl);
    hlsl.type = VKD3D_SHADER_STRUCTURE_TYPE_HLSL_SOURCE_INFO;
    hlsl.entry_point = entrypoint;
    hlsl.profile = target;

    memset(&info, 0, sizeof info);
    info.type = VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO;
    info.next = &hlsl;
    info.source.code = data;
    info.source.size = data_size;
    info.source_type = VKD3D_SHADER_SOURCE_HLSL;
    info.target_type = target_type(target);
    info.options = opts;
    info.option_count = n;
    info.log_level = VKD3D_SHADER_LOG_WARNING;
    info.source_name = filename;

    memset(&out, 0, sizeof out);
    ret = vkd3d_shader_compile(&info, &out, &messages);
    if (messages && messages[0] && error_messages)
        *error_messages = blob_of(messages, strlen(messages) + 1);
    vkd3d_shader_free_messages(messages);
    if (ret < 0)
        return ret == VKD3D_ERROR_OUT_OF_MEMORY ? E_OUTOFMEMORY : E_FAIL;
    *shader = blob_of(out.code, out.size);
    vkd3d_shader_free_shader_code(&out);
    return *shader ? S_OK : E_OUTOFMEMORY;
}

/* The preprocessed text (nv2a_draw_d3d11.c names its cache files by it),
 * NUL-terminated. vkd3d's text is not Windows' character for character
 * (spacing, line marks): names differ between the two compilers, which the
 * cache's key keeps apart anyway (xbox_ShaderCompilerId). */
HRESULT WINAPI D3DPreprocess(const void *data, SIZE_T size, const char *filename,
        const D3D_SHADER_MACRO *defines, ID3DInclude *include,
        ID3DBlob **shader, ID3DBlob **error_messages)
{
    struct vkd3d_shader_compile_info info;
    struct vkd3d_shader_code out;
    char *messages = NULL;
    int ret;

    if (shader)
        *shader = NULL;
    if (error_messages)
        *error_messages = NULL;
    if (!data || !shader)
        return E_INVALIDARG;
    if ((defines && defines[0].Name) || include)
        return E_NOTIMPL;

    memset(&info, 0, sizeof info);
    info.type = VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO;
    info.source.code = data;
    info.source.size = size;
    info.source_type = VKD3D_SHADER_SOURCE_HLSL;
    info.target_type = VKD3D_SHADER_TARGET_NONE;
    info.log_level = VKD3D_SHADER_LOG_WARNING;
    info.source_name = filename;

    memset(&out, 0, sizeof out);
    ret = vkd3d_shader_preprocess(&info, &out, &messages);
    if (messages && messages[0] && error_messages)
        *error_messages = blob_of(messages, strlen(messages) + 1);
    vkd3d_shader_free_messages(messages);
    if (ret < 0)
        return ret == VKD3D_ERROR_OUT_OF_MEMORY ? E_OUTOFMEMORY : E_FAIL;
    if (SUCCEEDED(D3DCreateBlob(out.size + 1, shader)) && *shader)
        memcpy(ID3D10Blob_GetBufferPointer(*shader), out.code, out.size);
    vkd3d_shader_free_shader_code(&out);
    return *shader ? S_OK : E_OUTOFMEMORY;
}

/* The compiler's name and version, for the shader disk cache's key (a
 * cache one compiler made is never read by another). */
const char *xbox_ShaderCompilerId(void)
{
    static char id[64];
    if (!id[0]) {
        const char *v = vkd3d_shader_get_version(NULL, NULL);
        snprintf(id, sizeof id, "%s", v && *v ? v : "vkd3d-shader");
    }
    return id;
}

#endif /* XBOX_D3D11 && !_WIN32 */
