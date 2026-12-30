#include "control/launchd.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    darwin_services *server;
    pid_t pid;
    const darwin_cred *cred;
    xpc_connection_t connection;
    xpc_object_t message;
    xpc_object_t reply;
    uid_t uid;
    // The value of the entitlement by which any user submits jobs to any domain and controls them, or NULL.
    const char *manager;
    launch_domain *domain;
    launch_job *job;
} launch_request;

// Asks for the answer to wait until the process ended.
enum { DEFERRED = -1 };

typedef struct {
    const char *name;
    int (*handle)(launch_request *request);
    bool modifies;
    bool job;
    // About the job that the caller is the process of.
    bool own;
} launch_verb;

static void defer(launch_request *request) {
    launch_waiter *waiter = calloc(1, sizeof(*waiter));
    waiter->connection = xpc_retain(request->connection);
    waiter->reply = xpc_retain(request->reply);
    waiter->next = request->job->waiters;
    request->job->waiters = waiter;
}

static int bootstrap(launch_request *request) {
    xpc_object_t plist = xpc_dictionary_get_dictionary(request->message, "definition");
    if (!plist) {
        return EINVAL;
    }
    const char *path = xpc_dictionary_get_string(request->message, "path");
    const char *bundle = xpc_dictionary_get_string(request->message, "bundle");
    bool deferred = xpc_dictionary_get_bool(request->message, "deferred");
    bool force = xpc_dictionary_get_bool(request->message, "force");
    if (bundle) {
        const char *label = xpc_dictionary_get_string(plist, "Label");
        xpc_object_t arguments = xpc_dictionary_get_array(plist, "ProgramArguments");
        if (!label || !*label ||
            (!xpc_dictionary_get_string(plist, "Program") && (!arguments || !xpc_array_get_count(arguments)))) {
            return EINVAL;
        }
        if (launch_domain_registered(request->domain, label)) {
            return EEXIST;
        }
        if (deferred) {
            return launch_domain_register(request->domain, label, bundle, path, plist, true);
        }
        launch_job *job;
        int error = launch_job_load(request->domain, path, plist, force, &job);
        if (error) {
            return error;
        }
        error = launch_domain_register(request->domain, label, bundle, path, plist, false);
        if (error) {
            launch_job_remove(job);
            return error;
        }
        job->manager = request->manager ? strdup(request->manager) : nullptr;
        launch_job_activate(job);
        return 0;
    }
    launch_job *job;
    int error = launch_job_load(request->domain, path, plist, force, &job);
    if (!error) {
        job->manager = request->manager ? strdup(request->manager) : nullptr;
        launch_job_activate(job);
    }
    return error;
}

static int bootout(launch_request *request) {
    const char *label = xpc_dictionary_get_string(request->message, "label");
    if (!label) {
        return EINVAL;
    }
    bool unregister = xpc_dictionary_get_bool(request->message, "unregister");
    bool wait = xpc_dictionary_get_bool(request->message, "wait");
    launch_job *job = launch_job_find(request->domain, label);
    bool permitted = !request->cred->uid || request->cred->uid == request->uid;
    if (job && !permitted && (!job->manager || !request->manager || strcmp(job->manager, request->manager))) {
        return EPERM;
    }
    bool registered = unregister && launch_domain_registered(request->domain, label);
    if (!job && !registered) {
        if (request->uid == request->cred->uid && xpc_dictionary_get_bool(request->message, "user-service")) {
            bool found = false;
            for (service_process *process = request->server->processes; process; process = process->next) {
                if (process->uid == request->uid && process->key && !strncmp(process->key, "user/", 5) &&
                    !strcmp(process->label, label)) {
                    darwin_service_stop(process, 5);
                    found = true;
                }
            }
            return found ? 0 : ESRCH;
        }
        return LAUNCH_ERROR_NOT_FOUND;
    }
    if (registered) {
        int error = launch_domain_unregister(request->domain, label);
        if (error) {
            return error;
        }
    }
    if (!job) {
        return 0;
    }
    request->job = job;
    if (wait) {
        defer(request);
    }
    if (!job->removed) {
        launch_job_remove(job);
    }
    return wait ? DEFERRED : 0;
}

static int debug_job(launch_request *request) {
    xpc_object_t overrides = xpc_dictionary_get_dictionary(request->message, "overrides");
    if (!overrides) {
        return EINVAL;
    }
    if (request->job->debug) {
        xpc_release(request->job->debug);
    }
    request->job->debug = xpc_retain(overrides);
    return 0;
}

static int handle_limits(launch_request *request) {
    xpc_object_t limits = xpc_dictionary_get_value(request->message, "limits");
    if (!limits) {
        launch_limits_describe(request->server, request->reply);
        return 0;
    }
    if (request->cred->uid != 0) {
        return EPERM;
    }
    return launch_limits_set(request->server, limits);
}

static int handle_config(launch_request *request) {
    if (request->cred->uid != 0) {
        return EPERM;
    }
    return launch_config_set(request->server, request->uid == LAUNCH_SYSTEM,
                             xpc_dictionary_get_string(request->message, "parameter"),
                             xpc_dictionary_get_string(request->message, "value"));
}

static int describe_registration(launch_request *request) {
    const char *label = xpc_dictionary_get_string(request->message, "label");
    if (!label) {
        return EINVAL;
    }
    xpc_dictionary_set_bool(request->reply, "registered", launch_domain_registered(request->domain, label));
    xpc_dictionary_set_bool(request->reply, "disabled", xpc_dictionary_get_bool(request->domain->disabled, label));
    return 0;
}

static int set_disabled(launch_request *request, bool disabled) {
    const char *label = xpc_dictionary_get_string(request->message, "label");
    return label ? launch_domain_disable(request->domain, label, disabled) : EINVAL;
}

static int enable(launch_request *request) {
    return set_disabled(request, false);
}

static int disable(launch_request *request) {
    return set_disabled(request, true);
}

static int kickstart(launch_request *request) {
    launch_job *job = request->job;
    bool restarts = job->process && xpc_dictionary_get_bool(request->message, "kill");
    job->suspended = (restarts || !job->process) && xpc_dictionary_get_bool(request->message, "suspended");
    if (restarts) {
        defer(request);
        job->relaunch = true;
        darwin_service_stop(job->process, launch_job_exit_timeout(job));
        return DEFERRED;
    }
    launch_job_start(job, "non-ipc demand");
    if (!job->process) {
        return EIO;
    }
    xpc_dictionary_set_int64(request->reply, "pid", job->process->pid);
    return 0;
}

static int signal_job(launch_request *request) {
    service_process *process = request->job->process;
    return process ? darwin_service_kill(process, (int)xpc_dictionary_get_int64(request->message, "signal")) : ESRCH;
}

static int stop(launch_request *request) {
    launch_job *job = request->job;
    if (job->process) {
        darwin_service_stop(job->process, launch_job_exit_timeout(job));
    }
    return 0;
}

static void describe(const launch_job *job, xpc_object_t description) {
    xpc_dictionary_set_string(description, "label", job->label);
    if (job->process) {
        xpc_dictionary_set_int64(description, "pid", job->process->pid);
    }
    if (job->exited) {
        xpc_dictionary_set_int64(description, "status", job->status);
    }
}

static int describe_job(launch_request *request) {
    launch_job *job = request->job;
    xpc_object_t reply = request->reply;
    describe(job, reply);
    xpc_dictionary_set_value(reply, "definition", job->plist);
    if (job->path) {
        xpc_dictionary_set_string(reply, "path", job->path);
    }
    if (job->manager) {
        xpc_dictionary_set_string(reply, "manager", job->manager);
    }
    if (job->reason) {
        xpc_dictionary_set_string(reply, "reason", job->reason);
    }
    xpc_dictionary_set_int64(reply, "runs", job->runs);
    xpc_dictionary_set_int64(reply, "throttle", launch_job_throttle(job));
    xpc_dictionary_set_int64(reply, "timeout", launch_job_exit_timeout(job));
    xpc_dictionary_set_value(reply, "environment", request->domain->environment);
    return 0;
}

static int describe_jobs(launch_request *request) {
    xpc_object_t jobs = xpc_array_create_empty();
    for (launch_job *job = request->domain->jobs; job; job = job->next) {
        xpc_object_t description = xpc_dictionary_create_empty();
        describe(job, description);
        xpc_array_append_value(jobs, description);
        xpc_release(description);
    }
    xpc_dictionary_set_value(request->reply, "jobs", jobs);
    xpc_release(jobs);
    return 0;
}

static int describe_disabled(launch_request *request) {
    xpc_dictionary_set_value(request->reply, "disabled", request->domain->disabled);
    return 0;
}

static int describe_environment(launch_request *request) {
    xpc_dictionary_set_value(request->reply, "environment", request->domain->environment);
    return 0;
}

static int set_environment(launch_request *request) {
    xpc_object_t variables = xpc_dictionary_get_dictionary(request->message, "variables");
    if (!variables) {
        return EINVAL;
    }
    xpc_dictionary_apply(variables, ^bool(const char *name, xpc_object_t value) {
        bool set = xpc_get_type(value) == XPC_TYPE_STRING;
        xpc_dictionary_set_value(request->domain->environment, name, set ? value : nullptr);
        return true;
    });
    return 0;
}

static launch_job *own_job(const launch_request *request) {
    for (service_process *process = request->server->processes; process; process = process->next) {
        if (process->pid == request->pid && process->job) {
            return process->job;
        }
    }
    return nullptr;
}

static int activate(launch_request *request) {
    const char *name = xpc_dictionary_get_string(request->message, "socket");
    if (!name) {
        return EINVAL;
    }
    launch_job *job = own_job(request);
    if (!job) {
        return ESRCH;
    }
    xpc_object_t descriptors = xpc_array_create_empty();
    int error = launch_sockets_activate(job, name, descriptors);
    xpc_dictionary_set_value(request->reply, "descriptors", descriptors);
    xpc_release(descriptors);
    return error;
}

static int check_in(launch_request *request) {
    launch_job *job = own_job(request);
    if (!job) {
        return ESRCH;
    }
    xpc_object_t sockets = xpc_dictionary_create_empty();
    int error = launch_sockets_activate_all(job, sockets);
    if (!error) {
        describe(job, request->reply);
        xpc_dictionary_set_value(request->reply, "definition", job->plist);
        xpc_dictionary_set_value(request->reply, "sockets", sockets);
    }
    xpc_release(sockets);
    return error;
}

static int receive_events(launch_request *request) {
    const char *stream = xpc_dictionary_get_string(request->message, "stream");
    if (!stream) {
        return EINVAL;
    }
    launch_job *job = own_job(request);
    if (!job || !job->process || job->process->pid != request->pid) {
        return ESRCH;
    }
    launch_events_subscribe(job, stream, request->connection);
    return 0;
}

static int perform(launch_request *request, const launch_verb *verb) {
    if (verb->own) {
        return verb->handle(request);
    }
    const darwin_cred *cred = request->cred;
    bool permitted = !cred->uid || cred->uid == request->uid;
    bool manages = request->manager && (verb->job || verb->handle == bootstrap || verb->handle == bootout);
    if (verb->modifies && !permitted && !manages) {
        return EPERM;
    }
    request->domain = launch_domain_find(request->server, request->uid);
    char user[256];
    if (!request->domain && permitted) {
        int error = darwin_users_name(request->server->container, request->uid, user, sizeof(user));
        if (error == 0) {
            request->domain = launch_domain_open(request->server, request->uid);
        } else if (error != ENOENT) {
            return error;
        }
    }
    if (!request->domain) {
        return LAUNCH_ERROR_NO_DOMAIN;
    }
    if (verb->job) {
        const char *label = xpc_dictionary_get_string(request->message, "label");
        request->job = label ? launch_job_find(request->domain, label) : nullptr;
        if (!request->job) {
            return LAUNCH_ERROR_NOT_FOUND;
        }
        const char *manager = request->job->manager;
        if (verb->modifies && !permitted && (!manager || strcmp(manager, request->manager))) {
            return EPERM;
        }
    }
    return verb->handle(request);
}

bool darwin_launch_request(darwin_services *server, pid_t pid, const darwin_cred *cred, xpc_connection_t connection,
                           xpc_object_t message, xpc_object_t reply) {
    static const launch_verb verbs[] = {
        {.name = "bootstrap", .handle = bootstrap, .modifies = true},
        {.name = "bootout", .handle = bootout, .modifies = true},
        {.name = "debug", .handle = debug_job, .modifies = true, .job = true},
        {.name = "limits", .handle = handle_limits},
        {.name = "config", .handle = handle_config, .modifies = true},
        {.name = "registration", .handle = describe_registration},
        {.name = "enable", .handle = enable, .modifies = true},
        {.name = "disable", .handle = disable, .modifies = true},
        {.name = "kickstart", .handle = kickstart, .modifies = true, .job = true},
        {.name = "kill", .handle = signal_job, .modifies = true, .job = true},
        {.name = "stop", .handle = stop, .modifies = true, .job = true},
        {.name = "job", .handle = describe_job, .job = true},
        {.name = "jobs", .handle = describe_jobs},
        {.name = "disabled", .handle = describe_disabled},
        {.name = "environment", .handle = describe_environment},
        {.name = "setenv", .handle = set_environment, .modifies = true},
        {.name = "activate", .handle = activate, .own = true},
        {.name = "checkin", .handle = check_in, .own = true},
        {.name = "events", .handle = receive_events, .own = true},
    };
    const char *name = xpc_dictionary_get_string(message, "launchd");
    launch_request request = {
        .server = server,
        .pid = pid,
        .cred = cred,
        .connection = connection,
        .message = message,
        .reply = reply,
        .uid = (uid_t)xpc_dictionary_get_int64(message, "domain"),
        .manager = xpc_dictionary_get_string(message, "manager"),
    };
    int error = ENOTSUP;
    for (size_t i = 0; i < sizeof(verbs) / sizeof(*verbs); ++i) {
        if (!strcmp(verbs[i].name, name)) {
            error = perform(&request, &verbs[i]);
        }
    }
    if (error == DEFERRED) {
        return false;
    }
    if (error) {
        xpc_dictionary_set_int64(reply, "error", error);
    }
    return true;
}
