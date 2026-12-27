/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Cleanroom com.apple.BlueTool XPC bootstrap bridge for Xiaomi 14 (houji, WCN7850) on iOS 18.6.2.
 * Injected into stock /usr/sbin/BlueTool via DYLD_INSERT_LIBRARIES. Interposes getopt() right at
 * the start of main() (after dyld finishes full image initialization) so Apple's stock Mach service
 * entitlement and LaunchDaemon job are preserved without replacing /usr/sbin/BlueTool.
 * HCI, pairing, keys, and audio profiles remain 100% in Apple's stock bluetoothd. */

#include <dispatch/dispatch.h>
#include <errno.h>
#include <os/log.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <xpc/xpc.h>

extern xpc_connection_t houji_xpc_create_mach_service(const char *, dispatch_queue_t, uint64_t)
    __asm__("_xpc_connection_create_mach_service");

static os_log_t g_log;

static int bt_power_on(void) {
    int result = EIO;
    size_t len = sizeof(result);
    if (sysctlbyname("kern.qbt_power_on", &result, &len, NULL, 0) != 0) {
        int e = errno;
        os_log(g_log, "HOUJI-BLUETOOL: sysctl kern.qbt_power_on failed errno=%d", e);
        /* A sandbox-denied sysctl read is nonfatal: UART.SK connect also starts WCN7850. */
        return (e == EPERM) ? 0 : e;
    }
    os_log(g_log, "HOUJI-BLUETOOL: kern.qbt_power_on -> %d (len=%zu)", result, len);
    return (len == sizeof(result)) ? result : EIO;
}

static int bt_state(void) {
    int result = EIO;
    size_t len = sizeof(result);
    if (sysctlbyname("kern.qbt_boot", &result, &len, NULL, 0) != 0) {
        int e = errno;
        os_log(g_log, "HOUJI-BLUETOOL: sysctl kern.qbt_boot failed errno=%d", e);
        return e;
    }
    os_log(g_log, "HOUJI-BLUETOOL: kern.qbt_boot -> %d", result);
    return (len == sizeof(result)) ? result : EIO;
}

static void handle_message(xpc_object_t message) {
    if (xpc_get_type(message) != XPC_TYPE_DICTIONARY) return;
    xpc_object_t reply = xpc_dictionary_create_reply(message);
    if (!reply) return;

    const char *msg_id = xpc_dictionary_get_string(message, "kMsgId");
    int error = ENOTSUP;

    if (msg_id && strcmp(msg_id, "RunBuiltinScript") == 0) {
        xpc_object_t args = xpc_dictionary_get_value(message, "kMsgArgs");
        const char *script = (args && xpc_get_type(args) == XPC_TYPE_DICTIONARY)
            ? xpc_dictionary_get_string(args, "script")
            : NULL;
        if (script && (strcmp(script, "boot") == 0 || strcmp(script, "init") == 0)) {
            error = bt_power_on();
        } else if (script && strcmp(script, "deepsleep") == 0) {
            error = bt_state();
            if (error == ENETDOWN || error == EPERM) error = 0;
        } else {
            error = EINVAL;
        }
        os_log(g_log, "HOUJI-BLUETOOL: RunBuiltinScript script=%{public}s err=%d",
               script ? script : "(null)", error);
    } else if (msg_id && strcmp(msg_id, "RunCommand") == 0) {
        os_log(g_log, "HOUJI-BLUETOOL: RunCommand (unsupported stub)");
        xpc_dictionary_set_string(reply, "output", "Unsupported controller command");
    } else {
        os_log(g_log, "HOUJI-BLUETOOL: unknown kMsgId=%{public}s", msg_id ? msg_id : "(null)");
    }

    xpc_dictionary_set_int64(reply, "result", error ? 1 : 0);
    if (!error) {
        char firmware[64];
        memset(firmware, 0, sizeof(firmware));
        size_t flen = sizeof(firmware) - 1;
        if (sysctlbyname("kern.qbt_firmware", firmware, &flen, NULL, 0) != 0 || !firmware[0]) {
            strlcpy(firmware, "WCN7850", sizeof(firmware));
        }
        xpc_dictionary_set_int64(reply, "manufacturer", 29); /* Qualcomm Technologies */
        xpc_dictionary_set_string(reply, "firmware", firmware);
    }

    xpc_connection_t remote = xpc_dictionary_get_remote_connection(message);
    if (remote) xpc_connection_send_message(remote, reply);
    xpc_release(reply);
}

static void run_houji_bluetool_service(void) {
    g_log = os_log_create("org.unixnu.houji", "BlueTool");
    os_log(g_log, "HOUJI-BLUETOOL: starting com.apple.BlueTool XPC service (pid=%d uid=%u)",
           (int)getpid(), (unsigned)getuid());

    dispatch_queue_t queue = dispatch_queue_create("org.unixnu.houji.bluetool", DISPATCH_QUEUE_SERIAL);
    xpc_connection_t listener = houji_xpc_create_mach_service(
        "com.apple.BlueTool", queue, XPC_CONNECTION_MACH_SERVICE_LISTENER);
    if (!listener) {
        os_log(g_log, "HOUJI-BLUETOOL: xpc_connection_create_mach_service failed");
        _exit(1);
    }

    xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
        if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
        xpc_connection_set_target_queue(peer, queue);
        xpc_connection_set_event_handler(peer, ^(xpc_object_t event) {
            handle_message(event);
        });
        xpc_connection_resume(peer);
    });
    xpc_connection_resume(listener);
    dispatch_main();
}

static int houji_getopt(int argc, char *const argv[], const char *optstring) {
    const char *prog = getprogname();
    if (prog && strcmp(prog, "BlueTool") == 0) {
        run_houji_bluetool_service();
    }
    return getopt(argc, argv, optstring);
}

struct houji_interpose_entry {
    const void *replacement;
    const void *original;
};

__attribute__((used))
static const struct houji_interpose_entry g_houji_bluetool_interpose[]
    __attribute__((section("__DATA,__interpose"))) = {
    { (const void *)houji_getopt, (const void *)getopt },
};
