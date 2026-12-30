#include "runner/services/jobs.h"
#include "runner/shim.h"

static void shim_xpc_set_event_stream_handler(const char *stream, dispatch_queue_t queue, xpc_handler_t handler) {
    // Stays open for as long as the process receives events.
    xpc_connection_t broker = darwin_xpc_broker();
    xpc_connection_set_target_queue(broker, queue);
    xpc_connection_set_event_handler(broker, ^(xpc_object_t event) {
        if (xpc_get_type(event) == XPC_TYPE_DICTIONARY) {
            handler(event);
        }
    });
    xpc_connection_activate(broker);
    xpc_object_t request = xpc_dictionary_create_empty();
    xpc_dictionary_set_string(request, "launchd", "events");
    xpc_dictionary_set_string(request, "stream", stream);
    xpc_connection_send_message_with_reply(broker, request, nullptr, ^(xpc_object_t reply) { (void)reply; });
    xpc_release(request);
}
DARWIN_SHIM(xpc_set_event_stream_handler)
