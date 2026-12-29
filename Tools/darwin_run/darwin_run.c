#include "LibSwiptermDarwinExtension.h"

#include <crt_externs.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

int posix_spawnattr_set_registered_ports_np(posix_spawnattr_t *attributes,
                                            mach_port_t ports[],
                                            uint32_t count);

enum { MAX_WORKERS = 4096, MAX_EXITED = 1024 };

typedef struct {
  pthread_mutex_t lock;
  pthread_cond_t changed;
  dispatch_queue_t queue;
  dispatch_group_t group;
  char worker_path[PATH_MAX];
  pid_t workers[MAX_WORKERS];
  bool launching[MAX_WORKERS];
  bool killed[MAX_WORKERS];
  bool closing;
  pid_t exited_pids[MAX_EXITED];
  int exited_statuses[MAX_EXITED];
  size_t exit_count;
} worker_host;

typedef struct {
  worker_host *host;
  uint64_t worker;
  mach_port_t bootstrap;
} launch_task;

typedef struct {
  worker_host *host;
  uint64_t worker;
} ended_task;

static void run_launch(void *raw) {
  launch_task task = *(launch_task *)raw;
  free(raw);
  worker_host *host = task.host;
  uint64_t worker = task.worker;

  pthread_mutex_lock(&host->lock);
  bool cancelled = host->closing || host->killed[worker];
  if (cancelled) {
    host->launching[worker] = false;
    pthread_cond_broadcast(&host->changed);
  }
  pthread_mutex_unlock(&host->lock);
  if (cancelled) {
    mach_port_deallocate(mach_task_self(), task.bootstrap);
    return;
  }

  char **environment = *_NSGetEnviron();
  size_t env_count = 0;
  while (environment[env_count] != nullptr) {
    ++env_count;
  }
  char *variables[env_count + 2];
  memcpy(variables, environment, env_count * sizeof(*variables));
  variables[env_count] = "DISABLE_TWEAKS=1";
  variables[env_count + 1] = nullptr;

  posix_spawnattr_t attributes;
  posix_spawnattr_init(&attributes);
  posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
  posix_spawnattr_set_registered_ports_np(&attributes, &task.bootstrap, 1);
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDWR,
                                   0);
  posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_RDWR,
                                   0);
  posix_spawn_file_actions_addinherit_np(&actions, STDERR_FILENO);
  char *const arguments[] = {host->worker_path, nullptr};
  pid_t process = 0;
  int error = posix_spawn(&process, host->worker_path, &actions, &attributes,
                          arguments, variables);
  posix_spawn_file_actions_destroy(&actions);
  posix_spawnattr_destroy(&attributes);
  mach_port_deallocate(mach_task_self(), task.bootstrap);
  if (error != 0) {
    fprintf(stderr, "darwin_run: worker %s: %s\n", host->worker_path,
            strerror(error));
    pthread_mutex_lock(&host->lock);
    host->launching[worker] = false;
    pthread_cond_broadcast(&host->changed);
    pthread_mutex_unlock(&host->lock);
    return;
  }

  pthread_mutex_lock(&host->lock);
  host->workers[worker] = process;
  bool should_kill = host->killed[worker] || host->closing;
  host->launching[worker] = false;
  pthread_cond_broadcast(&host->changed);
  pthread_mutex_unlock(&host->lock);
  if (should_kill) {
    kill(process, SIGKILL);
  }
}

static void worker_launch(void *context, uint64_t worker,
                          mach_port_t bootstrap) {
  worker_host *host = context;
  if (worker >= MAX_WORKERS) {
    mach_port_deallocate(mach_task_self(), bootstrap);
    fprintf(stderr, "darwin_run: too many workers\n");
    return;
  }
  pthread_mutex_lock(&host->lock);
  host->launching[worker] = true;
  pthread_mutex_unlock(&host->lock);
  launch_task *task = malloc(sizeof(*task));
  *task = (launch_task){.host = host, .worker = worker, .bootstrap = bootstrap};
  dispatch_group_async_f(host->group, host->queue, task, run_launch);
}

static void worker_kill(void *context, uint64_t worker) {
  worker_host *host = context;
  if (worker >= MAX_WORKERS) {
    return;
  }
  pthread_mutex_lock(&host->lock);
  host->killed[worker] = true;
  pid_t process = host->workers[worker];
  pthread_cond_broadcast(&host->changed);
  pthread_mutex_unlock(&host->lock);
  if (process > 0) {
    kill(process, SIGKILL);
  }
}

static void run_ended(void *raw) {
  ended_task task = *(ended_task *)raw;
  free(raw);
  worker_host *host = task.host;
  uint64_t worker = task.worker;

  pthread_mutex_lock(&host->lock);
  while (host->launching[worker]) {
    pthread_cond_wait(&host->changed, &host->lock);
  }
  pid_t process = host->workers[worker];
  host->workers[worker] = 0;
  pthread_mutex_unlock(&host->lock);
  if (process <= 0) {
    return;
  }
  int status = 0;
  while (waitpid(process, &status, 0) < 0 && errno == EINTR) {
  }
}

static void worker_ended(void *context, uint64_t worker) {
  worker_host *host = context;
  if (worker >= MAX_WORKERS) {
    return;
  }
  ended_task *task = malloc(sizeof(*task));
  *task = (ended_task){.host = host, .worker = worker};
  dispatch_group_async_f(host->group, host->queue, task, run_ended);
}

static void process_exited(void *context, pid_t process, int status) {
  worker_host *host = context;
  pthread_mutex_lock(&host->lock);
  if (host->exit_count < MAX_EXITED) {
    host->exited_pids[host->exit_count] = process;
    host->exited_statuses[host->exit_count++] = status;
  }
  pthread_cond_broadcast(&host->changed);
  pthread_mutex_unlock(&host->lock);
}

static int worker_wait(worker_host *host, pid_t process) {
  pthread_mutex_lock(&host->lock);
  for (size_t seen = 0;;) {
    for (; seen < host->exit_count; ++seen) {
      if (host->exited_pids[seen] == process) {
        int status = host->exited_statuses[seen];
        pthread_mutex_unlock(&host->lock);
        return status;
      }
    }
    pthread_cond_wait(&host->changed, &host->lock);
  }
}

static void worker_host_destroy(worker_host *host,
                                swipterm_darwin_container *container) {
  pthread_mutex_lock(&host->lock);
  host->closing = true;
  pthread_cond_broadcast(&host->changed);
  pthread_mutex_unlock(&host->lock);
  if (container != nullptr) {
    swipterm_darwin_destroy(container);
  }
  dispatch_group_wait(host->group, DISPATCH_TIME_FOREVER);
  dispatch_release(host->group);
  dispatch_release(host->queue);
  for (size_t index = 0; index < MAX_WORKERS; ++index) {
    pid_t process = host->workers[index];
    if (process > 0) {
      kill(process, SIGKILL);
      while (waitpid(process, nullptr, 0) < 0 && errno == EINTR) {
      }
      host->workers[index] = 0;
    }
  }
  pthread_cond_destroy(&host->changed);
  pthread_mutex_destroy(&host->lock);
}

static void show_listeners(void *context,
                           const swipterm_darwin_listener *listeners,
                           size_t count) {
  if (!*(const bool *)context) {
    return;
  }
  fprintf(stderr, "darwin_run: %zu listeners\n", count);
  for (size_t index = 0; index < count; ++index) {
    const swipterm_darwin_listener *item = &listeners[index];
    fprintf(stderr, "  %s [%s]:%u at %u, %s (%d)%s\n",
            item->udp ? "udp" : "tcp", item->address, item->port,
            item->device_port, item->name ?: "?", item->process,
            item->session ? "" : ", service");
  }
}

int main(int argc, char **argv) {
  const char *user = "root";
  const char *working_directory = "/";
  // host:guest[:ro]
  char *mounts[16];
  int mount_count = 0;
  // name:uid[:password], an administrator
  char *users[4];
  int user_count = 0;
  // Whose agents run next to the daemons.
  const char *login = nullptr;
  bool verbose = false;
  bool worker_mode = false;
  // The format of a volume that does not exist yet.
  swipterm_darwin_data_format format = SWIPTERM_DARWIN_DATA_FAKEFS;
  static const char usage[] =
      "usage: darwin_run [-alw] [-u user] [-d directory] [-m host:guest[:ro]] "
      "[-U name:uid[:password]] [-s user] "
      "system data path [argument ...]\n";
  int option;
  while ((option = getopt(argc, argv, "ad:lm:s:u:U:w")) != -1) {
    switch (option) {
    case 'a':
      format = SWIPTERM_DARWIN_DATA_APFS;
      break;
    case 'w':
      worker_mode = true;
      break;
    case 'U':
      if (user_count < 4) {
        users[user_count++] = optarg;
      }
      break;
    case 'm':
      if (mount_count < 16) {
        mounts[mount_count++] = optarg;
      }
      break;
    case 's':
      login = optarg;
      break;
    case 'l':
      verbose = true;
      break;
    case 'd':
      working_directory = optarg;
      break;
    case 'u':
      user = optarg;
      break;
    default:
      fprintf(stderr, "%s", usage);
      return 2;
    }
  }
  if (argc - optind < 3) {
    fprintf(stderr, "%s", usage);
    return 2;
  }
  char executable[PATH_MAX], folder[PATH_MAX], runner[PATH_MAX], run[PATH_MAX];
  uint32_t size = sizeof(executable);
  if (_NSGetExecutablePath(executable, &size) != 0 ||
      !realpath(dirname(executable), folder)) {
    perror("darwin_run");
    return 1;
  }
  snprintf(runner, sizeof(runner), "%s/swipterm-darwin-runner", folder);
  snprintf(run, sizeof(run), "%s.run", argv[optind + 1]);
  char *error = nullptr;
  if (swipterm_darwin_cleanup(run, &error) != 0) {
    fprintf(stderr, "darwin_run: %s\n", error);
    return 1;
  }
  if (access(argv[optind + 1], F_OK) != 0 &&
      swipterm_darwin_data_create(argv[optind + 1], format, &error) != 0) {
    fprintf(stderr, "darwin_run: %s\n", error);
    return 1;
  }
  if (swipterm_darwin_data_prepare(argv[optind], argv[optind + 1], nullptr,
                                   nullptr, &error) != 0) {
    fprintf(stderr, "darwin_run: %s\n", error);
    return 1;
  }
  for (int index = 0; index < user_count; ++index) {
    char *name = users[index];
    char *uid = strchr(name, ':');
    if (uid == nullptr) {
      fprintf(stderr, "%s", usage);
      return 2;
    }
    *uid++ = '\0';
    char *password = strchr(uid, ':');
    if (password != nullptr) {
      *password++ = '\0';
    }
    char home[PATH_MAX];
    snprintf(home, sizeof(home), "/Users/%s", name);
    if (swipterm_darwin_data_create_user(argv[optind + 1], name, name,
                                         (uid_t)atoi(uid), 20, home, "/bin/zsh",
                                         password, true, &error) != 0 ||
        swipterm_darwin_data_create_home(argv[optind + 1], home + 1,
                                         (uid_t)atoi(uid), 20, &error) != 0) {
      fprintf(stderr, "darwin_run: %s\n", error);
      return 1;
    }
  }
  swipterm_darwin_options options = {
      .system_path = argv[optind],
      .data_path = argv[optind + 1],
      .hostname = "darwin-run",
      .runner_path = runner,
      .run_path = run,
      .callbacks = {.listeners_changed = show_listeners, .context = &verbose},
  };
  swipterm_darwin_container *container = nullptr;
  worker_host *workers = nullptr;
  if (worker_mode) {
    workers = calloc(1, sizeof(*workers));
    pthread_mutex_init(&workers->lock, nullptr);
    pthread_cond_init(&workers->changed, nullptr);
    workers->queue = dispatch_queue_create("swipterm.darwin_run.workers",
                                           DISPATCH_QUEUE_CONCURRENT);
    workers->group = dispatch_group_create();
    snprintf(workers->worker_path, sizeof(workers->worker_path),
             "%s/darwin_worker", folder);
    swipterm_darwin_workers config = {
        .idle_workers = 4,
        .worker_launch = worker_launch,
        .worker_kill = worker_kill,
        .worker_ended = worker_ended,
        .process_exited = process_exited,
        .context = workers,
    };
    if (swipterm_darwin_create_with_workers(&options, &config, &container,
                                            &error) != 0) {
      fprintf(stderr, "darwin_run: %s\n", error);
      worker_host_destroy(workers, nullptr);
      free(workers);
      return 1;
    }
  } else if (swipterm_darwin_create(&options, &container, &error) != 0) {
    fprintf(stderr, "darwin_run: %s\n", error);
    return 1;
  }
  for (int index = 0; index < mount_count; ++index) {
    char *host = mounts[index];
    char *guest = strchr(host, ':');
    if (guest == nullptr) {
      fprintf(stderr, "darwin_run: -m %s: expected host:guest[:ro]\n", host);
      if (workers != nullptr) {
        worker_host_destroy(workers, container);
        free(workers);
      } else {
        swipterm_darwin_destroy(container);
      }
      return 2;
    }
    *guest++ = '\0';
    char *flags = strchr(guest, ':');
    if (flags != nullptr) {
      *flags++ = '\0';
    }
    bool read_only = flags != nullptr && strcmp(flags, "ro") == 0;
    if (swipterm_darwin_mount(container, host, guest, read_only, 0, 0,
                              &error) != 0) {
      fprintf(stderr, "darwin_run: %s\n", error);
      if (workers != nullptr) {
        worker_host_destroy(workers, container);
        free(workers);
      } else {
        swipterm_darwin_destroy(container);
      }
      return 1;
    }
  }
  if (login != nullptr) {
    swipterm_darwin_start_services(container, login);
  }
  const char *path = argv[optind + 2];
  const char **arguments = (const char **)&argv[optind + 2];
  static const char *environment[] = {"PATH=/usr/bin:/bin:/usr/sbin:/sbin",
                                      "TERM=xterm-256color", "LANG=C", nullptr};
  swipterm_darwin_spawn_options spawn = {
      .user = user,
      .path = path,
      .argv = arguments,
      .envp = environment,
      .working_directory = working_directory,
      .stdio = {0, 1, 2},
  };
  pid_t pid;
  if (swipterm_darwin_spawn(container, &spawn, &pid, &error) != 0) {
    fprintf(stderr, "darwin_run: %s\n", error);
    if (workers != nullptr) {
      worker_host_destroy(workers, container);
      free(workers);
    } else {
      swipterm_darwin_destroy(container);
    }
    return 1;
  }
  int status = 0;
  if (workers != nullptr) {
    status = worker_wait(workers, pid);
    worker_host_destroy(workers, container);
    free(workers);
  } else {
    while (waitpid(pid, &status, 0) < 0) {
      if (errno != EINTR) {
        perror("waitpid");
        swipterm_darwin_destroy(container);
        return 1;
      }
    }
    swipterm_darwin_destroy(container);
  }
  if (WIFSIGNALED(status)) {
    fprintf(stderr, "darwin_run: terminated by signal %d\n", WTERMSIG(status));
    return 128 + WTERMSIG(status);
  }
  return WEXITSTATUS(status);
}
