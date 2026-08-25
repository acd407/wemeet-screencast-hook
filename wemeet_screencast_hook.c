#define _GNU_SOURCE

#include <dbus/dbus.h>
#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PORTAL_BUS_NAME "org.freedesktop.portal.Desktop"
#define PORTAL_PATH "/org/freedesktop/portal/desktop"
#define SCREENCAST_IFACE "org.freedesktop.portal.ScreenCast"
#define REQUEST_IFACE "org.freedesktop.portal.Request"

#define SELECT_SOURCES "SelectSources"
#define START_METHOD "Start"
#define RESPONSE_SIGNAL "Response"

/* How long to keep waiting for the SelectSources response before giving up
 * and forwarding Start anyway (milliseconds). */
#define WAIT_TIMEOUT_MS 60000
#define DISPATCH_STEP_MS 50

static int debug_enabled = 0;

static volatile int select_sources_pending = 0;

static const char *trace_path = NULL;

/* Millisecond monotonic clock. */
static long long
now_mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Human-readable wall clock for the trace file. */
static void
now_wall(char *buf, size_t len)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    localtime_r(&ts.tv_sec, &tm);
    snprintf(buf, len, "%02d:%02d:%02d.%03d",
             tm.tm_hour, tm.tm_min, tm.tm_sec,
             (int)(ts.tv_nsec / 1000000));
}

/* Append a timestamped trace line to a file the caller can read. Enabled when
 * WEMEET_SCREENCAST_HOOK_TRACE points at a writable path (e.g. in $HOME that
 * flatpak has been granted). */
static void
trace(const char *event)
{
    if (trace_path == NULL || trace_path[0] == '\0') {
        return;
    }

    char wall[64];
    now_wall(wall, sizeof(wall));

    FILE *f = fopen(trace_path, "a");
    if (f == NULL) {
        return;
    }

    fprintf(f, "[%s] mono=%lld %s\n", wall, now_mono_ms(), event);
    fclose(f);
}

static void
debug(const char *fmt, ...)
{
    if (!debug_enabled) {
        return;
    }

    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

static void *
must_dlsym(const char *symbol)
{
    dlerror();

    void *ptr = dlsym(RTLD_NEXT, symbol);
    const char *err = dlerror();

    if (err != NULL || ptr == NULL) {
        fprintf(stderr,
                "[wemeet-screencast-hook] failed to resolve %s: %s\n",
                symbol,
                err != NULL ? err : "unknown error");
        abort();
    }

    return ptr;
}

static int
is_portal_method_call(DBusMessage *message, const char *member)
{
    if (message == NULL ||
        dbus_message_get_type(message) != DBUS_MESSAGE_TYPE_METHOD_CALL) {
        return 0;
    }

    const char *m = dbus_message_get_member(message);
    if (m == NULL || strcmp(m, member) != 0) {
        return 0;
    }

    const char *iface = dbus_message_get_interface(message);
    if (iface == NULL || strcmp(iface, SCREENCAST_IFACE) != 0) {
        return 0;
    }

    const char *path = dbus_message_get_path(message);
    if (path != NULL && strcmp(path, PORTAL_PATH) != 0) {
        return 0;
    }

    const char *dest = dbus_message_get_destination(message);
    if (dest != NULL && strcmp(dest, PORTAL_BUS_NAME) != 0) {
        return 0;
    }

    return 1;
}

static int
is_select_sources(DBusMessage *message)
{
    return is_portal_method_call(message, SELECT_SOURCES);
}

static int
is_start(DBusMessage *message)
{
    return is_portal_method_call(message, START_METHOD);
}

/* Called by libdbus while it dispatches incoming messages. We use it to learn
 * when the portal has emitted the SelectSources Response, so we can let a
 * queued Start go through only once sources are actually selected. */
static DBusHandlerResult
response_filter(DBusConnection *connection,
                DBusMessage    *message,
                void           *user_data)
{
    (void)connection;
    (void)user_data;

    if (message == NULL ||
        dbus_message_get_type(message) != DBUS_MESSAGE_TYPE_SIGNAL) {
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    }

    if (!dbus_message_is_signal(message, REQUEST_IFACE, RESPONSE_SIGNAL)) {
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    }

    /* The portal Request.Response carries (u code, a{sv} results). Any
     * successful response is good enough to treat the pending SelectSources
     * as finished; screen sharing drives the sessions serially. */
    DBusMessageIter it;
    if (!dbus_message_iter_init(message, &it) ||
        dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_UINT32) {
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    }

    dbus_uint32_t code = 1;
    dbus_message_iter_get_basic(&it, &code);

    debug("[wemeet-screencast-hook] Request.Response code=%u\n", code);

    if (code == 0) {
        trace("Request.Response code=0 (select sources completed)");
        select_sources_pending = 0;
    }

    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

static void
ensure_filter(DBusConnection *connection)
{
    static int installed = 0;

    if (installed) {
        return;
    }

    dbus_bool_t ok = dbus_connection_add_filter(connection,
                                                response_filter,
                                                NULL,
                                                NULL);
    if (ok) {
        installed = 1;
        debug("[wemeet-screencast-hook] response filter installed\n");
    }
}

/* Block the calling thread, driving the D-Bus connection's message dispatch,
 * until the pending SelectSources Response arrives (or we time out). */
static void
wait_for_select_sources(DBusConnection *connection)
{
    struct timespec step;
    step.tv_sec = 0;
    step.tv_nsec = DISPATCH_STEP_MS * 1000 * 1000;

    int elapsed = 0;

    debug("[wemeet-screencast-hook] waiting for SelectSources response\n");
    trace("Start attempted, waiting for select sources response");

    while (select_sources_pending && elapsed < WAIT_TIMEOUT_MS) {
        dbus_connection_read_write_dispatch(connection,
                                            DISPATCH_STEP_MS);
        nanosleep(&step, NULL);
        elapsed += DISPATCH_STEP_MS;
    }

    if (select_sources_pending) {
        fprintf(stderr,
                "[wemeet-screencast-hook] timeout waiting for SelectSources response, forwarding Start anyway\n");
        trace("timeout waiting, forwarding Start anyway");
    } else {
        trace("forwarding Start (sources selected)");
    }

    select_sources_pending = 0;
}

/* dbus_connection_send_with_reply */

typedef dbus_bool_t (*real_dbus_connection_send_with_reply_t)(
    DBusConnection  *connection,
    DBusMessage     *message,
    DBusPendingCall **pending_return,
    int              timeout_milliseconds
);

dbus_bool_t
dbus_connection_send_with_reply(DBusConnection  *connection,
                                DBusMessage     *message,
                                DBusPendingCall **pending_return,
                                int              timeout_milliseconds)
{
    static real_dbus_connection_send_with_reply_t real_func = NULL;

    if (real_func == NULL) {
        real_func = (real_dbus_connection_send_with_reply_t)
            must_dlsym("dbus_connection_send_with_reply");
    }

    ensure_filter(connection);

    if (is_select_sources(message)) {
        select_sources_pending = 1;
        debug("[wemeet-screencast-hook] SelectSources sent, marking pending\n");
        trace("SelectSources sent");
    } else if (is_start(message) && select_sources_pending) {
        wait_for_select_sources(connection);
        debug("[wemeet-screencast-hook] forwarding Start after sources selected\n");
    }

    return real_func(connection,
                     message,
                     pending_return,
                     timeout_milliseconds);
}

/* dbus_connection_send_with_reply_and_block */

typedef DBusMessage *(*real_dbus_connection_send_with_reply_and_block_t)(
    DBusConnection *connection,
    DBusMessage    *message,
    int             timeout_milliseconds,
    DBusError      *error
);

DBusMessage *
dbus_connection_send_with_reply_and_block(DBusConnection *connection,
                                          DBusMessage    *message,
                                          int             timeout_milliseconds,
                                          DBusError      *error)
{
    static real_dbus_connection_send_with_reply_and_block_t real_func = NULL;

    if (real_func == NULL) {
        real_func = (real_dbus_connection_send_with_reply_and_block_t)
            must_dlsym("dbus_connection_send_with_reply_and_block");
    }

    ensure_filter(connection);

    if (is_select_sources(message)) {
        select_sources_pending = 1;
        debug("[wemeet-screencast-hook] SelectSources sent (block), marking pending\n");
        trace("SelectSources sent (block)");
    } else if (is_start(message) && select_sources_pending) {
        wait_for_select_sources(connection);
        debug("[wemeet-screencast-hook] forwarding Start (block) after sources selected\n");
    }

    return real_func(connection,
                     message,
                     timeout_milliseconds,
                     error);
}

/* dbus_connection_send */

typedef dbus_bool_t (*real_dbus_connection_send_t)(
    DBusConnection *connection,
    DBusMessage    *message,
    dbus_uint32_t  *client_serial
);

dbus_bool_t
dbus_connection_send(DBusConnection *connection,
                     DBusMessage    *message,
                     dbus_uint32_t  *client_serial)
{
    static real_dbus_connection_send_t real_func = NULL;

    if (real_func == NULL) {
        real_func = (real_dbus_connection_send_t)
            must_dlsym("dbus_connection_send");
    }

    ensure_filter(connection);

    if (is_select_sources(message)) {
        select_sources_pending = 1;
        debug("[wemeet-screencast-hook] SelectSources sent (send), marking pending\n");
        trace("SelectSources sent (send)");
    } else if (is_start(message) && select_sources_pending) {
        wait_for_select_sources(connection);
        debug("[wemeet-screencast-hook] forwarding Start (send) after sources selected\n");
    }

    return real_func(connection,
                     message,
                     client_serial);
}

/* dbus_connection_send_preallocated */

typedef void (*real_dbus_connection_send_preallocated_t)(
    DBusConnection      *connection,
    DBusPreallocatedSend *preallocated,
    DBusMessage         *message,
    dbus_uint32_t       *client_serial
);

void
dbus_connection_send_preallocated(DBusConnection       *connection,
                                  DBusPreallocatedSend *preallocated,
                                  DBusMessage          *message,
                                  dbus_uint32_t        *client_serial)
{
    static real_dbus_connection_send_preallocated_t real_func = NULL;

    if (real_func == NULL) {
        real_func = (real_dbus_connection_send_preallocated_t)
            must_dlsym("dbus_connection_send_preallocated");
    }

    ensure_filter(connection);

    if (is_select_sources(message)) {
        select_sources_pending = 1;
        debug("[wemeet-screencast-hook] SelectSources sent (preallocated), marking pending\n");
        trace("SelectSources sent (preallocated)");
    } else if (is_start(message) && select_sources_pending) {
        wait_for_select_sources(connection);
        debug("[wemeet-screencast-hook] forwarding Start (preallocated) after sources selected\n");
    }

    real_func(connection,
              preallocated,
              message,
              client_serial);
}

__attribute__((constructor))
static void
wemeet_screencast_hook_init(void)
{
    const char *debug_env = getenv("WEMEET_SCREENCAST_HOOK_DEBUG");

    if (debug_env != NULL && strcmp(debug_env, "0") != 0) {
        debug_enabled = 1;
    }

    trace_path = getenv("WEMEET_SCREENCAST_HOOK_TRACE");

    fprintf(stderr,
            "[wemeet-screencast-hook] loaded libdbus hook, debug=%d trace=%s\n",
            debug_enabled,
            trace_path != NULL ? trace_path : "(none)");
}
