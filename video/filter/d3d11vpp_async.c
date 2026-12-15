// SPDX-License-Identifier: LGPL-2.1-or-later

#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <windows.h>
#include <d3d11_1.h>

#include "common/common.h"
#include "common/msg.h"
#include "filters/f_async_queue.h"
#include "filters/filter_internal.h"
#include "misc/dispatch.h"
#include "osdep/threads.h"
#include "osdep/timer.h"
#include "osdep/windows_utils.h"
#include "video/d3d.h"
#include "video/mp_image.h"

#include "d3d11vpp_async.h"

// Keep both the driver call and its GPU completion off the presentation
// thread. A second thread using the VO's immediate context still blocks VO.
struct async_vpp {
    struct mp_filter *root, *parent;
    struct mp_stream_info info;
    struct mp_async_queue *input, *output;
    struct mp_pin *processed;
    struct mp_dispatch_queue *dispatch;
    mp_thread thread;
    bool started, stop;
    atomic_bool failed;
};

static MP_THREAD_VOID run_vpp(void *arg)
{
    struct async_vpp *p = arg;
    mp_thread_set_name("d3d11/vpp");
    while (!p->stop) {
        mp_filter_graph_run(p->root);
        if (mp_filter_has_failed(p->root)) {
            atomic_store(&p->failed, true);
            mp_filter_wakeup(p->parent);
        }
        mp_dispatch_queue_process(p->dispatch, INFINITY);
    }
    MP_THREAD_RETURN();
}

static void wakeup_vpp(void *arg)
{
    struct async_vpp *p = arg;
    mp_dispatch_interrupt(p->dispatch);
}

static void interrupt_vpp(void *arg)
{
    struct async_vpp *p = arg;
    mp_filter_graph_interrupt(p->root);
}

static void async_reset(struct mp_filter *f)
{
    struct async_vpp *p = f->priv;
    mp_async_queue_reset(p->input);
    mp_async_queue_reset(p->output);
    mp_dispatch_lock(p->dispatch);
    mp_filter_reset(p->root);
    atomic_store(&p->failed, false);
    mp_dispatch_interrupt(p->dispatch);
    mp_dispatch_unlock(p->dispatch);
    mp_async_queue_resume(p->input);
    mp_async_queue_resume(p->output);
}

static void async_destroy(struct mp_filter *f)
{
    struct async_vpp *p = f->priv;
    if (p->started) {
        mp_dispatch_lock(p->dispatch);
        p->stop = true;
        mp_dispatch_interrupt(p->dispatch);
        mp_dispatch_unlock(p->dispatch);
        mp_thread_join(p->thread);
    }
    mp_filter_free_children(f);
    talloc_free(p->root);
    talloc_free(p->input);
    talloc_free(p->output);
}

static void async_process(struct mp_filter *f)
{
    struct async_vpp *p = f->priv;
    if (atomic_load(&p->failed)) {
        mp_filter_internal_mark_failed(f);
        return;
    }
    mp_pin_transfer_data(f->ppins[1], p->processed);
}

static const struct mp_filter_info async_filter = {
    .name = "d3d11vpp_async",
    .priv_size = sizeof(struct async_vpp),
    .process = async_process,
    .reset = async_reset,
    .destroy = async_destroy,
};

struct mp_filter *vpp_async_create(struct mp_filter *parent, void *opts,
    struct mp_filter *(*create)(struct mp_filter *, void *, struct mp_async_queue *))
{
    struct mp_stream_info *info = mp_filter_find_stream_info(parent);
    if (!info || !info->hwdec_devs) {
        talloc_free(opts);
        return NULL;
    }
    struct mp_filter *f = mp_filter_create(parent, &async_filter);
    if (!f) {
        talloc_free(opts);
        return NULL;
    }
    struct async_vpp *p = f->priv;
    p->parent = f;
    p->dispatch = mp_dispatch_create(p);
    p->root = mp_filter_create_root(f->global);
    p->info.hwdec_devs = info->hwdec_devs;
    p->root->stream_info = &p->info;
    mp_filter_graph_set_wakeup_cb(p->root, wakeup_vpp, p);
    mp_dispatch_set_onlock_fn(p->dispatch, interrupt_vpp, p);

    p->input = mp_async_queue_create();
    p->output = mp_async_queue_create();
    struct mp_filter *vp = create(p->root, opts, p->output);
    if (!vp)
        goto fail;
    mp_filter_add_pin(f, MP_PIN_IN, "in");
    mp_filter_add_pin(f, MP_PIN_OUT, "out");
    struct mp_filter *in = mp_async_queue_create_filter(f, MP_PIN_IN, p->input);
    struct mp_filter *source = mp_async_queue_create_filter(p->root, MP_PIN_OUT, p->input);
    struct mp_filter *sink = mp_async_queue_create_filter(p->root, MP_PIN_IN, p->output);
    struct mp_filter *out = mp_async_queue_create_filter(f, MP_PIN_OUT, p->output);
    mp_pin_connect(in->pins[0], f->ppins[0]);
    mp_pin_connect(vp->pins[0], source->pins[0]);
    mp_pin_connect(sink->pins[0], vp->pins[1]);
    p->processed = out->pins[0];
    if (mp_thread_create(&p->thread, run_vpp, p))
        goto fail;
    p->started = true;
    mp_async_queue_resume(p->input);
    mp_async_queue_resume(p->output);
    return f;
fail:
    talloc_free(f);
    return NULL;
}

// The decoder's array textures and the VO's output pool belong to the VO
// device. Only intermediate textures cross the device boundary. Keep each
// temporal reference alive until its last use by the video processor.
struct surface {
    struct mp_log *log;
    ID3D11Texture2D *local, *remote;
    IDXGIKeyedMutex *write, *read, *held;
    struct mp_image *ref;
    bool used;
};

enum { MAX_INPUTS = 8 };

struct vpp_bridge {
    struct mp_log *log;
    ID3D11Device *vo, *device;
    ID3D11DeviceContext *vo_ctx, *ctx;
    struct surface inputs[MAX_INPUTS], output;
};

bool vpp_bridge_supports_refs(UINT past, UINT future)
{
    // Allow one spare for the entering picture while the oldest retires.
    return past <= MAX_INPUTS - 2 && future <= MAX_INPUTS - 2 - past;
}

static void free_surface(struct surface *s)
{
    if (s->held)
        IDXGIKeyedMutex_ReleaseSync(s->held, 0);
    SAFE_RELEASE(s->write);
    SAFE_RELEASE(s->read);
    SAFE_RELEASE(s->local);
    SAFE_RELEASE(s->remote);
    mp_image_unrefp(&s->ref);
    *s = (struct surface){0};
}

void vpp_bridge_reset(struct vpp_bridge *b)
{
    if (!b)
        return;
    for (int n = 0; n < MP_ARRAY_SIZE(b->inputs); n++)
        free_surface(&b->inputs[n]);
    free_surface(&b->output);
}

static void destroy_bridge(void *arg)
{
    struct vpp_bridge *b = arg;
    vpp_bridge_reset(b);
    SAFE_RELEASE(b->ctx);
    SAFE_RELEASE(b->vo_ctx);
    SAFE_RELEASE(b->device);
}

struct vpp_bridge *vpp_bridge_create(ID3D11Device *vo, struct mp_log *log)
{
    struct vpp_bridge *b = talloc_zero(NULL, struct vpp_bridge);
    b->log = log;
    talloc_set_destructor(b, destroy_bridge);
    IDXGIDevice *dxgi = NULL;
    IDXGIAdapter *adapter = NULL;
    d3d_load_dlls();
    if (!d3d11_D3D11CreateDevice ||
        FAILED(ID3D11Device_QueryInterface(vo, &IID_IDXGIDevice, (void **)&dxgi)) ||
        FAILED(IDXGIDevice_GetAdapter(dxgi, &adapter))) {
        goto done;
    }
    DXGI_ADAPTER_DESC desc;
    if (FAILED(IDXGIAdapter_GetDesc(adapter, &desc)) || desc.VendorId != 0x10de)
        goto done;
    b->vo = vo;
    ID3D11Device_GetImmediateContext(vo, &b->vo_ctx);
    d3d11_D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL,
        D3D11_CREATE_DEVICE_VIDEO_SUPPORT, NULL, 0, D3D11_SDK_VERSION,
        &b->device, NULL, &b->ctx);
    // Prefer the presentation device over work queued several frames ahead.
    IDXGIDevice *worker = NULL;
    if (b->device && SUCCEEDED(ID3D11Device_QueryInterface(b->device,
                                     &IID_IDXGIDevice, (void **)&worker))) {
        IDXGIDevice_SetGPUThreadPriority(worker, -1);
        IDXGIDevice_Release(worker);
    }
done:
    SAFE_RELEASE(adapter);
    SAFE_RELEASE(dxgi);
    if (!b->device)
        TA_FREEP(&b);
    return b;
}

ID3D11Device *vpp_bridge_device(struct vpp_bridge *b)
{
    return b->device;
}

static bool init_surface(struct surface *s, ID3D11Device *from, ID3D11Device *to,
                         ID3D11Texture2D *original)
{
    if (s->local)
        return true;
    D3D11_TEXTURE2D_DESC desc;
    ID3D11Texture2D_GetDesc(original, &desc);
    desc.ArraySize = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = 0;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
                     D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    ID3D11Device1 *dev = NULL;
    IDXGIResource1 *res = NULL;
    HANDLE handle = NULL;
    bool ok = SUCCEEDED(ID3D11Device_CreateTexture2D(from, &desc, NULL, &s->local)) &&
        SUCCEEDED(ID3D11Texture2D_QueryInterface(s->local, &IID_IDXGIResource1, (void **)&res)) &&
        SUCCEEDED(IDXGIResource1_CreateSharedHandle(res, NULL,
            DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, NULL, &handle)) &&
        SUCCEEDED(ID3D11Device_QueryInterface(to, &IID_ID3D11Device1, (void **)&dev)) &&
        SUCCEEDED(ID3D11Device1_OpenSharedResource1(dev, handle, &IID_ID3D11Texture2D,
                                                    (void **)&s->remote)) &&
        SUCCEEDED(ID3D11Texture2D_QueryInterface(s->local, &IID_IDXGIKeyedMutex,
                                                 (void **)&s->write)) &&
        SUCCEEDED(ID3D11Texture2D_QueryInterface(s->remote, &IID_IDXGIKeyedMutex,
                                                 (void **)&s->read));
    if (handle)
        CloseHandle(handle);
    SAFE_RELEASE(dev);
    SAFE_RELEASE(res);
    if (!ok) {
        MP_VERBOSE(s, "Could not share D3D11 texture (format %u).\n", desc.Format);
        free_surface(s);
    }
    return ok;
}

// The runtime can hold a device lock while waiting for the other device.
// Avoid locking out presentation during a long GPU operation.
static bool acquire(struct surface *s, IDXGIKeyedMutex *mutex, UINT64 key)
{
    int64_t limit = mp_time_ns() + MP_TIME_MS_TO_NS(500);
    HRESULT hr;
    do {
        hr = IDXGIKeyedMutex_AcquireSync(mutex, key, 1);
    } while (hr == WAIT_TIMEOUT && mp_time_ns() < limit);
    if (hr != S_OK) {
        MP_VERBOSE(s, "Could not acquire shared texture: %#lx\n", (unsigned long)hr);
        return false;
    }
    s->held = mutex;
    return true;
}

static bool release(struct surface *s, UINT64 key)
{
    HRESULT hr = IDXGIKeyedMutex_ReleaseSync(s->held, key);
    if (FAILED(hr)) {
        MP_VERBOSE(s, "Could not release shared texture: %s\n", mp_HRESULT_to_str(hr));
        return false;
    }
    s->held = NULL;
    return true;
}

static bool publish(struct surface *s, ID3D11DeviceContext *ctx)
{
    if (!release(s, 1))
        return false;
    ID3D11DeviceContext_Flush(ctx);
    return acquire(s, s->read, 1);
}

// A seek invalidates temporal references, but the shareable textures still
// match the processor. Keep the allocations until the format changes.
void vpp_bridge_flush(struct vpp_bridge *b)
{
    if (!b)
        return;
    for (int n = 0; n < MP_ARRAY_SIZE(b->inputs); n++) {
        struct surface *s = &b->inputs[n];
        if (s->held && !release(s, 0))
            free_surface(s);
        mp_image_unrefp(&s->ref);
        s->used = false;
    }
}

ID3D11Texture2D *vpp_bridge_input(struct vpp_bridge *b, struct mp_image *img)
{
    struct surface *s = NULL;
    for (int n = 0; n < MP_ARRAY_SIZE(b->inputs); n++) {
        struct surface *cur = &b->inputs[n];
        if (cur->ref && cur->ref->planes[0] == img->planes[0] &&
            cur->ref->planes[1] == img->planes[1])
        {
            cur->used = true;
            return cur->remote;
        }
        if (!cur->ref && !s)
            s = cur;
    }
    ID3D11Texture2D *src = (void *)img->planes[0];
    if (!s) {
        MP_VERBOSE(b, "No free input surface.\n");
        return NULL;
    }
    s->log = b->log;
    if (!init_surface(s, b->vo, b->device, src) ||
        !acquire(s, s->write, 0)) {
        return NULL;
    }
    ID3D11DeviceContext_CopySubresourceRegion(b->vo_ctx, (ID3D11Resource *)s->local,
        0, 0, 0, 0, (ID3D11Resource *)src, (uintptr_t)img->planes[1], NULL);
    if (!publish(s, b->vo_ctx))
        return NULL;
    s->ref = mp_image_new_ref(img);
    if (!s->ref)
        return NULL;
    s->used = true;
    return s->remote;
}

ID3D11Texture2D *vpp_bridge_output(struct vpp_bridge *b, ID3D11Texture2D *dst)
{
    struct surface *s = &b->output;
    s->log = b->log;
    if (!init_surface(s, b->device, b->vo, dst) ||
        !acquire(s, s->write, 0)) {
        return NULL;
    }
    return s->local;
}

bool vpp_bridge_finish(struct vpp_bridge *b, ID3D11Texture2D *dst)
{
    struct surface *s = &b->output;
    if (!publish(s, b->ctx))
        return false;
    ID3D11DeviceContext_CopyResource(b->vo_ctx, (ID3D11Resource *)dst,
                                    (ID3D11Resource *)s->remote);
    if (!release(s, 0))
        return false;
    for (int n = 0; n < MP_ARRAY_SIZE(b->inputs); n++) {
        struct surface *in = &b->inputs[n];
        if (in->ref && !in->used) {
            if (!release(in, 0))
                return false;
            mp_image_unrefp(&in->ref);
        }
        in->used = false;
    }
    return true;
}
