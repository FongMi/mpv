#include "libmpv_common.h"

static int unload(int64_t id)
{
    char value[32];
    snprintf(value, sizeof(value), "%" PRId64, id);
    const char *args[] = {"unload-script", value, NULL};
    return mpv_command(ctx, args);
}

static void check_client(mpv_handle *client)
{
    if (!client)
        fail("Failed to create client\n");
    int64_t id = mpv_client_id(client);
    if (unload(id) != MPV_ERROR_COMMAND)
        fail("Accepted a non-script client\n");
    mpv_event *event;
    while ((event = mpv_wait_event(client, 0))->event_id != MPV_EVENT_NONE) {
        if (event->event_id == MPV_EVENT_SHUTDOWN)
            fail("Sent shutdown to a non-script client\n");
    }
    mpv_destroy(client);
    if (unload(id) != MPV_ERROR_COMMAND)
        fail("Accepted a destroyed client\n");
}

static void check_script(const char *path)
{
    const char *args[] = {"load-script", path, NULL};
    mpv_node result;
    if (mpv_command_ret(ctx, args, &result) < 0 ||
        result.format != MPV_FORMAT_NODE_MAP || result.u.list->num != 1 ||
        strcmp(result.u.list->keys[0], "client_id") != 0 ||
        result.u.list->values[0].format != MPV_FORMAT_INT64)
        fail("Expected a script client ID\n");
    int64_t id = result.u.list->values[0].u.int64;
    mpv_free_node_contents(&result);

    if (id <= 0 || unload(id) < 0 || unload(id) != MPV_ERROR_COMMAND)
        fail("Expected exactly one successful unload\n");
    while (true) {
        mpv_event *event = mpv_wait_event(ctx, 5);
        if (event->event_id == MPV_EVENT_NONE)
            fail("Script did not receive shutdown\n");
        if (event->event_id == MPV_EVENT_CLIENT_MESSAGE) {
            mpv_event_client_message *msg = event->data;
            if (msg->num_args == 1 && !strcmp(msg->args[0], "unloaded"))
                return;
        }
    }
}

int main(int argc, char *argv[])
{
    ctx = mpv_create();
    if (!ctx)
        return 1;
    initialize();
    if (unload(0) != MPV_ERROR_COMMAND || unload(-1) != MPV_ERROR_COMMAND)
        fail("Accepted an invalid client ID\n");
    check_client(mpv_create_client(ctx, "ordinary"));
    check_client(mpv_create_weak_client(ctx, "weak"));
    if (argc == 2)
        check_script(argv[1]);
    mpv_terminate_destroy(ctx);
    return 0;
}
