#include "control/launchd.h"
#include "shared/program.h"

#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int compare(const void *left, const void *right) {
    const swipterm_darwin_listener *a = left, *b = right;
    int order = a->udp != b->udp ? (a->udp ? 1 : -1) : a->port != b->port ? a->port - b->port : 0;
    return order ?: strcmp(a->address, b->address) ?: a->process - b->process;
}

static const char *job_program(const launch_job *job) {
    xpc_object_t arguments = xpc_dictionary_get_array(job->plist, "ProgramArguments");
    const char *path = xpc_dictionary_get_string(job->plist, "Program")
                           ?: arguments ? xpc_array_get_string(arguments, 0)
                                        : nullptr;
    const char *leaf = path ? strrchr(path, '/') : nullptr;
    return leaf ? leaf + 1 : path ?: job->label;
}

static void add(darwin_services *server, const ipc_listener *source, swipterm_darwin_listener listener) {
    listener.udp = source->udp;
    listener.v6only = source->v6only;
    listener.port = source->port;
    listener.device_port = server->container->registry->ports.device[source->port];
    inet_ntop(source->inet6 ? AF_INET6 : AF_INET, source->address, listener.address, sizeof(listener.address));
    if (source->inet6 && source->scope_id && IN6_IS_ADDR_LINKLOCAL((const struct in6_addr *)source->address)) {
        char ifname[IF_NAMESIZE];
        if (if_indextoname(source->scope_id, ifname)) {
            size_t len = strlen(listener.address);
            snprintf(listener.address + len, sizeof(listener.address) - len, "%%%s", ifname);
        }
    }
    server->listeners = reallocf(server->listeners, (server->listener_count + 1) * sizeof(listener));
    server->listeners[server->listener_count++] = listener;
}

static void collect(darwin_services *server) {
    for (const client *peer = server->clients; peer; peer = peer->next) {
        for (size_t index = 0; index < peer->listener_count; ++index) {
            add(server, &peer->listeners[index],
                (swipterm_darwin_listener){.process = peer->pid, .name = peer->name, .session = !peer->service});
        }
    }
    for (const launch_domain *domain = server->domains; domain; domain = domain->next) {
        for (const launch_job *job = domain->jobs; job; job = job->next) {
            for (const launch_socket *socket = job->sockets; socket; socket = socket->next) {
                if (socket->network) {
                    add(server, &socket->listener, (swipterm_darwin_listener){.name = job_program(job)});
                }
            }
        }
    }
}

// Processes share the listeners that they inherited. The oldest one stands for them, and for launchd.
static void merge(darwin_services *server) {
    swipterm_darwin_listener *listeners = server->listeners;
    size_t unique = 0;
    for (size_t index = 0; index < server->listener_count; ++index) {
        swipterm_darwin_listener *previous = unique ? &listeners[unique - 1] : nullptr;
        if (!previous || previous->udp != listeners[index].udp || previous->port != listeners[index].port ||
            strcmp(previous->address, listeners[index].address) != 0) {
            listeners[unique++] = listeners[index];
            continue;
        }
        if (!previous->process) {
            previous->process = listeners[index].process;
            previous->name = listeners[index].name;
        }
        previous->session |= listeners[index].session;
        previous->v6only &= listeners[index].v6only;
    }
    server->listener_count = unique;
}

void darwin_listeners_changed(darwin_services *server) {
    darwin_ports *ports = &server->container->registry->ports;
    swipterm_darwin_listener *previous = server->listeners;
    size_t previous_count = server->listener_count;
    server->listeners = nullptr;
    server->listener_count = 0;
    collect(server);
    if (server->listener_count) {
        qsort(server->listeners, server->listener_count, sizeof(*server->listeners), compare);
        merge(server);
    }
    for (size_t index = 0; index < previous_count; ++index) {
        uint16_t port = previous[index].port;
        uint8_t mask = 0;
        for (size_t other = 0; other < server->listener_count; ++other) {
            if (server->listeners[other].port == port) {
                mask |= server->listeners[other].udp ? DARWIN_PORT_UDP : DARWIN_PORT_TCP;
            }
        }
        ports->listening[port] = mask;
    }
    for (size_t index = 0; index < server->listener_count; ++index) {
        uint16_t port = server->listeners[index].port;
        uint8_t mask = 0;
        for (size_t other = 0; other < server->listener_count; ++other) {
            if (server->listeners[other].port == port) {
                mask |= server->listeners[other].udp ? DARWIN_PORT_UDP : DARWIN_PORT_TCP;
            }
        }
        ports->listening[port] = mask;
        uint16_t stale = ports->guest[port];
        if (stale && stale != port && !ports->listening[stale]) {
            if (atomic_compare_exchange_strong(&ports->guest[port], &stale, 0)) {
                uint16_t expected = port;
                atomic_compare_exchange_strong(&ports->device[stale], &expected, 0);
            }
        }
    }
    free(previous);
    const swipterm_darwin_callbacks *callbacks = &server->container->callbacks;
    callbacks->listeners_changed(callbacks->context, server->listeners, server->listener_count);
}

static void replace(client *peer, ipc_listener *listeners, size_t count) {
    free(peer->listeners);
    peer->listeners = listeners;
    peer->listener_count = count;
    darwin_listeners_changed(peer->server);
}

static void identify(client *peer) {
    darwin_container *container = peer->server->container;
    const darwin_slot *slot = darwin_member(container->registry, peer->pid);
    darwin_program program;
    if (!slot || darwin_program_read(container, slot, &program) != 0) {
        return;
    }
    const char *leaf = strrchr(program.path, '/');
    peer->name = strdup(leaf ? leaf + 1 : program.path);
    peer->service = slot->service;
    darwin_program_free(&program);
}

bool darwin_listeners_receive(client *peer, const ipc_packet *packet) {
    size_t size = packet->header.size;
    if (size % sizeof(ipc_listener) != 0) {
        return false;
    }
    if (!peer->name) {
        identify(peer);
    }
    ipc_listener *listeners = malloc(size);
    memcpy(listeners, packet->data, size);
    replace(peer, listeners, size / sizeof(*listeners));
    return ipc_send(peer->fd, &(ipc_packet){.header.kind = IPC_LISTENERS});
}

void darwin_listeners_disconnect(client *peer) {
    if (peer->listener_count) {
        replace(peer, nullptr, 0);
    }
    free(peer->listeners);
    free(peer->name);
}
