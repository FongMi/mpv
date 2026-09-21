#define MPV_CPLUGIN_DYNAMIC_SYM
#include <mpv/client.h>

MPV_EXPORT int mpv_open_cplugin(mpv_handle *handle);

int mpv_open_cplugin(mpv_handle *handle)
{
    while (mpv_wait_event(handle, -1)->event_id != MPV_EVENT_SHUTDOWN)
        continue;

    const char *args[] = {"script-message-to", "main", "unloaded", NULL};
    return mpv_command(handle, args) < 0 ? -1 : 0;
}
