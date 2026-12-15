/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "libmpv_common.h"

static void test_file_loading(char *file)
{
    const char *cmd[] = {"loadfile", file, NULL};
    command(cmd);
    bool loaded = false;
    bool finished = false;
    while (!finished) {
        mpv_event *event = wrap_wait_event();
        switch (event->event_id) {
        case MPV_EVENT_FILE_LOADED:
            // make sure it loads before exiting
            loaded = true;
            break;
        case MPV_EVENT_END_FILE:
            if (loaded)
                finished = true;
            break;
        }
    }
    if (!finished)
        fail("Unable to load test file!\n");
}

// Changing vf here must affect even a single-frame input. An asynchronous
// video-reconfig handler would be too late.
static void test_video_params_hook(char *file)
{
    if (mpv_hook_add(ctx, 1, "on_video_params", 0) < 0)
        fail("Could not register video input hook\n");

    set_property_string("image-display-duration", "0.1");
    for (int n = 0; n < 2; n++) {
        set_property_string("pause", "yes");
        set_property_string("vf", "");
        reload_file(file);
        bool called = false;
        bool presented = false;
        for (;;) {
            mpv_event *event = wrap_wait_event();
            if (event->event_id == MPV_EVENT_HOOK) {
                mpv_event_hook *hook = event->data;
                if (called || presented || strcmp(hook->name, "on_video_params"))
                    fail("Unexpected video input hook\n");
                uint64_t id = hook->id;
                called = true;
                check_int("video-params/w", 16);
                check_int("video-params/h", 16);
                set_property_string("vf", "format=gamma=pq");
                if (mpv_hook_continue(ctx, id) < 0)
                    fail("Could not continue video input hook\n");
            } else if (event->event_id == MPV_EVENT_PLAYBACK_RESTART) {
                if (!called)
                    fail("Presented a frame before the video input hook\n");
                check_string("video-out-params/gamma", "pq");
                presented = true;
                set_property_string("pause", "no");
            } else if (event->event_id == MPV_EVENT_END_FILE) {
                if (!presented)
                    fail("No filtered frame presented\n");
                break;
            }
        }
    }
}

int main(int argc, char *argv[])
{
    if (argc != 2)
        return 1;

    ctx = mpv_create();
    if (!ctx)
        return 1;

    atexit(exit_cleanup);

    initialize();

    const char *fmt = "================ TEST: %s ================\n";
    printf(fmt, "test_file_loading");
    test_file_loading(argv[1]);
    printf(fmt, "test_video_params_hook");
    test_video_params_hook(argv[1]);
    printf("================ SHUTDOWN ================\n");

    command_string("quit");
    while (wrap_wait_event()->event_id != MPV_EVENT_SHUTDOWN) {}

    return 0;
}
