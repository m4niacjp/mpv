// SPDX-License-Identifier: LGPL-2.1-or-later

#include <limits.h>

#include "common/common.h"
#include "common/global.h"
#include "common/msg_control.h"
#include "filters/f_async_queue.h"
#include "filters/filter_internal.h"
#include "osdep/timer.h"
#include "video/filter/d3d11vpp_async.h"
#include "video/hwdec.h"
#include "video/mp_image.h"

// Exercise both filter graphs and the real queue/reset protocol without
// requiring a particular GPU or a second player to own RTX processing.
static void process(struct mp_filter *f)
{
    if (!mp_pin_can_transfer_data(f->ppins[1], f->ppins[0]))
        return;
    struct mp_frame frame = mp_pin_out_read(f->ppins[0]);
    if (frame.type == MP_FRAME_VIDEO) {
        struct mp_image *img = frame.data;
        if (img->pts < 0) {
            mp_frame_unref(&frame);
            mp_filter_internal_mark_failed(f);
            return;
        }
        img->pts++;
    }
    mp_pin_in_write(f->ppins[1], frame);
}

static const struct mp_filter_info mock = {
    .name = "vpp_mock",
    .process = process,
};

static struct mp_filter *create(struct mp_filter *parent, void *opts,
                                struct mp_async_queue *output)
{
    struct mp_filter *f = mp_filter_create(parent, &mock);
    mp_filter_add_pin(f, MP_PIN_IN, "in");
    mp_filter_add_pin(f, MP_PIN_OUT, "out");
    mp_async_queue_set_config(output, (struct mp_async_queue_config){
        .max_bytes = 1024 * 1024,
        .max_samples = 4,
    });
    return f;
}

static void transfer(struct mp_filter *root, struct mp_filter *f, int start,
                     int count, bool reset)
{
    int next = 0, received = 0;
    int64_t deadline = mp_time_ns() + MP_TIME_S_TO_NS(5);
    while (mp_time_ns() < deadline) {
        mp_filter_graph_run(root);
        if (mp_filter_has_failed(f)) {
            mp_require(start < 0);
            return;
        }
        if (next <= count && mp_pin_in_needs_data(f->pins[0])) {
            struct mp_frame frame = MP_EOF_FRAME;
            if (next < count) {
                struct mp_image *img = mp_image_alloc(IMGFMT_Y8, 16, 16);
                mp_require(img);
                img->pts = start + next;
                frame = MAKE_FRAME(MP_FRAME_VIDEO, img);
            }
            mp_require(mp_pin_in_write(f->pins[0], frame));
            next++;
        }
        if (reset && next >= 4) {
            mp_filter_reset(f);
            return;
        }
        if (!mp_pin_out_request_data(f->pins[1]) || reset) {
            mp_sleep_ns(MP_TIME_US_TO_NS(100));
            continue;
        }
        struct mp_frame frame = mp_pin_out_read(f->pins[1]);
        if (frame.type == MP_FRAME_EOF) {
            mp_require(start >= 0 && received == count);
            return;
        }
        mp_require(frame.type == MP_FRAME_VIDEO);
        struct mp_image *img = frame.data;
        mp_require(img->pts == start + received + 1);
        received++;
        mp_frame_unref(&frame);
    }
    mp_require(false);
}

int main(void)
{
    mp_time_init();
    mp_require(vpp_bridge_supports_refs(2, 1));
    mp_require(!vpp_bridge_supports_refs(UINT_MAX, 1));
    mp_require(!vpp_bridge_supports_refs(1, UINT_MAX));
    struct mpv_global *global = talloc_zero(NULL, struct mpv_global);
    mp_msg_init(global);
    struct mp_stream_info info = {.hwdec_devs = hwdec_devices_create()};
    struct mp_filter *root = mp_filter_create_root(global);
    root->stream_info = &info;
    struct mp_filter *f = vpp_async_create(root, NULL, create);
    mp_require(f);
    transfer(root, f, 0, 32, false);
    for (int n = 0; n < 5; n++) {
        mp_filter_reset(f);
        transfer(root, f, 100, 8, true);
        transfer(root, f, 200, 1, false);
    }
    mp_filter_reset(f);
    transfer(root, f, -1, 1, false);
    mp_filter_reset(f);
    transfer(root, f, 300, 3, false);
    talloc_free(root);
    hwdec_devices_destroy(info.hwdec_devs);
    mp_msg_uninit(global);
    talloc_free(global);
    return 0;
}
