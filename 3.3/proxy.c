#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <netdb.h>
#include <stdint.h>
#include <stdlib.h>
#include <strings.h>
#include <time.h>
#include "picohttpparser.h"
#include "cache.h"

#define DEFAULT_PORT 80
#define DEFAULT_CACHE_MB 64
#define SHUTDOWN_TIMEOUT_SEC 5
#define MIB (1024 * 1024)

#define BUF_SIZE 65536
#define HEADERS_COUNT 100
#define MAX_URL_LEN 2048
#define MAX_HOST_LEN 256
#define MAX_PORT_LEN 16
#define MAX_PATH_LEN 2048

typedef struct SignalThreadArgs{
    sigset_t signals;
    int server;
} SignalThreadArgs;

typedef struct ServerThreadArgs{
    CacheEntry *entry;
    char host[MAX_HOST_LEN];
    char port[MAX_PORT_LEN];
    char rel_path[MAX_PATH_LEN];
} ServerThreadArgs;

typedef struct ResponseHeaders{
    int status;
    long long content_length;
    size_t header_len;
    size_t body_in_buf;
} ResponseHeaders;

Cache global_cache;

pthread_cond_t fd_limit = PTHREAD_COND_INITIALIZER;
pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

int active_clients = 0;
unsigned long released_fds = 0;

static atomic_int stop_requested = 0;

int total_active_threads = 0;
pthread_cond_t all_threads_done = PTHREAD_COND_INITIALIZER;

static void *signal_thread(void *arg){
    SignalThreadArgs *args = arg;
    int sig;
    int err = sigwait(&args->signals, &sig);
    if (err != 0){
        printf("sigwait: %s\n", strerror(err));
    }

    pthread_mutex_lock(&lock);
    stop_requested = 1;
    pthread_cond_broadcast(&fd_limit);
    pthread_mutex_unlock(&lock);

    if (shutdown(args->server, SHUT_RDWR) == -1){
        printf("shutdown: %s\n", strerror(errno));
    }
    return NULL;
}

static void notify_fd_released(int is_client){
    pthread_mutex_lock(&lock);
    if (is_client){
        active_clients--;
    }
    released_fds++;
    pthread_cond_signal(&fd_limit);
    pthread_mutex_unlock(&lock);
}

void thread_started(void){
    pthread_mutex_lock(&lock);
    total_active_threads++;
    pthread_mutex_unlock(&lock);
}

void thread_finished(void){
    pthread_mutex_lock(&lock);
    total_active_threads--;
    if (total_active_threads == 0){
        pthread_cond_signal(&all_threads_done);
    }
    pthread_mutex_unlock(&lock);
}

int send_all(int fd, const void *buf, size_t len){
    ssize_t bytes_write;

    while(len > 0){
        bytes_write = send(fd, buf, len, MSG_NOSIGNAL);
        if (bytes_write <= 0){
            if (bytes_write == -1 && errno == EINTR){
                continue;
            }
            return -1;
        }
        buf = (const char *)buf + bytes_write;
        len -= (size_t)bytes_write;
    }
    return 0;
}

int send_error(int client, int status){
    int err;
    int len;
    char bad_response[256];
    const char *msg;

    msg = (status == 400) ? "Bad Request" :
          (status == 500) ? "Internal Server Error" :
          (status == 501) ? "Not Implemented" :
          (status == 502) ? "Bad Gateway" :
          (status == 505) ? "HTTP Version Not Supported" : "Error";

    len = snprintf(bad_response, sizeof(bad_response),
            "HTTP/1.0 %d %s\r\n"
            "Content-Length: 0\r\n"
            "Connection: close\r\n\r\n",
            status, msg);

    if (len < 0 || (size_t)len >= sizeof(bad_response)){
        return -1;
    }

    err = send_all(client, bad_response, (size_t)len);
    return err;
}

int parse_url(const char *url, char *host, char *port, char *rel_path){
    size_t hp_len;
    size_t host_len;
    size_t port_len;
    size_t rel_path_len;
    char *hn_end;
    char *sep;

    if (strncmp(url, "http://", 7) != 0){
        return -1;
    }

    url += 7;

    if (*url == '['){
        return -1;
    }

    hn_end = strchr(url, '/');
    hp_len = (hn_end == NULL) ? strlen(url) : (size_t)(hn_end - url);

    if (hp_len >= MAX_HOST_LEN + MAX_PORT_LEN || hp_len == 0){
        return -1;
    }

    sep = memchr(url, ':', hp_len);
    host_len = (sep == NULL) ? hp_len : (size_t)(sep - url);

    if (host_len == 0 || host_len >= MAX_HOST_LEN){
        return -1;
    }

    memcpy(host, url, host_len);
    host[host_len] = '\0';

    if (sep == NULL){
        memcpy(port, "80", 3);
    }
    else{
        port_len = hp_len - host_len - 1;
        if (port_len == 0 || port_len >= MAX_PORT_LEN){
            return -1;
        }
        memcpy(port, sep + 1, port_len);
        port[port_len] = '\0';
    }

    if (hn_end == NULL){
        memcpy(rel_path, "/", 2);
    }
    else{
        rel_path_len = strlen(url) - hp_len;
        if (rel_path_len >= MAX_PATH_LEN){
            return -1;
        }
        memcpy(rel_path, url + hp_len, rel_path_len);
        rel_path[rel_path_len] = '\0';
    }

    return 0;
}

int connect_to_server(const char *host, const char *port){
    int err;
    int remote_fd = -1;

    struct addrinfo *res, *rp;
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_flags = AI_NUMERICSERV;

    err = getaddrinfo(host, port, &hints, &res);
    if (err){
        printf("getaddrinfo: %s\n", gai_strerror(err));
        return -1;
    }

    rp = res;
    while (rp){
        remote_fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (remote_fd == -1){
            printf("socket: %s\n", strerror(errno));
            freeaddrinfo(res);
            return -2;
        }

        err = connect(remote_fd, rp->ai_addr, rp->ai_addrlen);
        if (err == 0){
            break;
        }
        printf("connect: %s\n", strerror(errno));
        close(remote_fd);
        remote_fd = -1;
        rp = rp->ai_next;
    }

    freeaddrinfo(res);
    return remote_fd;
}

int send_request(int remote_fd, const char *host, const char *port, const char *rel_path){
    int len;
    char request[MAX_PATH_LEN + MAX_HOST_LEN + MAX_PORT_LEN + 64];

    int default_port = strcmp(port, "80") == 0;

    len = snprintf(request, sizeof(request),
        "GET %s HTTP/1.0\r\n"
        "Host: %s%s%s\r\n"
        "Connection: close\r\n\r\n",
        rel_path, host,
        default_port ? "" : ":",
        default_port ? "" : port);

    if (len < 0 || (size_t)len >= sizeof(request)){
        return -1;
    }

    return send_all(remote_fd, request, (size_t)len);
}

long long parse_content_length(const char *val, size_t len){
    char tmp[32];
    if (len == 0 || len >= sizeof(tmp)){
        return -1;
    }
    memcpy(tmp, val, len);
    tmp[len] = '\0';

    char *endptr = NULL;
    errno = 0;
    long long res = strtoll(tmp, &endptr, 10);
    if (errno != 0 || endptr == tmp || *endptr != '\0' || res < 0){
        return -1;
    }
    return res;
}

static int read_response_headers(int fd, char buf[BUF_SIZE], ResponseHeaders *response){
    struct phr_header headers[HEADERS_COUNT];
    size_t num_headers, msg_len;
    const char *msg;
    int minor_version, parsed = -2;
    size_t used = 0;

    while (parsed == -2){
        if (used == BUF_SIZE){
            return -1;
        }
        ssize_t n = read(fd, buf + used, BUF_SIZE - used);
        if (n == -1 && errno == EINTR){
            continue;
        }
        if (n <= 0){
            return -1;
        }

        size_t previous = used;
        used += (size_t)n;
        num_headers = HEADERS_COUNT;
        parsed = phr_parse_response(buf, used, &minor_version, &response->status,
                                    &msg, &msg_len, headers, &num_headers, previous);
    }

    if (parsed < 0){
        return -1;
    }

    response->header_len = (size_t)parsed;
    response->body_in_buf = used - response->header_len;
    response->content_length = -1;
    for (size_t i = 0; i < num_headers; i++){
        if (headers[i].name_len == 14 && strncasecmp(headers[i].name, "Content-Length", 14) == 0){
            response->content_length = parse_content_length(headers[i].value, headers[i].value_len);
            if (response->content_length < 0){
                return -1;
            }
        }
    }

    if (minor_version == 1){
        buf[7] = '0';
    }
    return 0;
}

CacheState download_to_cache(int remote_fd, CacheEntry *entry){
    char buf[BUF_SIZE];
    ResponseHeaders response;
    if (read_response_headers(remote_fd, buf, &response) == -1){
        return FAILED;
    }

    long long remaining = response.content_length;
    if (response.header_len > global_cache.max_size || (remaining >= 0 && remaining > global_cache.max_size - response.header_len)){
        printf("Ответ превышает лимит кэша (%zu байт): %s\n", global_cache.max_size, entry->url);
        return FAILED;
    }
    if (cache_append_block(&global_cache, entry, buf, response.header_len) == -1){
        return FAILED;
    }

    const char *data = buf + response.header_len;
    size_t available = response.body_in_buf;
    while (remaining != 0){
        size_t limit = sizeof(buf);
        if (remaining > 0 && remaining < (long long)limit){
            limit = (size_t)remaining;
        }

        if (available == 0){
            ssize_t n = read(remote_fd, buf, limit);
            if (n == -1 && errno == EINTR){
                continue;
            }
            if (n < 0 || (n == 0 && remaining > 0)){
                return FAILED;
            }
            if (n == 0){
                break;
            }
            data = buf;
            available = (size_t)n;
        }

        size_t len = available < limit ? available : limit;
        if (cache_append_block(&global_cache, entry, data, len) == -1){
            return FAILED;
        }
        if (remaining > 0){
            remaining -= (long long)len;
        }
        available = 0;
    }

    return response.status == 200 ? COMPLETE : NON_CACHEABLE;
}

void *server_thread(void *arg){
    pthread_detach(pthread_self());

    ServerThreadArgs *task = arg;
    CacheState state = FAILED;

    int remote_fd = connect_to_server(task->host, task->port);
    if (remote_fd >= 0){
        if (send_request(remote_fd, task->host, task->port, task->rel_path) == 0){
            state = download_to_cache(remote_fd, task->entry);
        }

        close(remote_fd);
        notify_fd_released(0);
    }

    cache_release_writer(&global_cache, task->entry, state);
    free(task);
    thread_finished();
    return NULL;
}

int serve_from_cache(int client, CacheEntry *entry){
    CacheBlock *curr = NULL;
    size_t block_offset = 0;
    int started = 0;

    while (1){
        pthread_mutex_lock(&entry->mutex);

        if (curr == NULL){
            curr = entry->head;
        }

        while (!global_cache.shutting_down && entry->state == LOADING &&
               (curr == NULL || (block_offset == curr->size && curr->next == NULL))){
            pthread_cond_wait(&entry->data_ready, &entry->mutex);
            if (curr == NULL){
                curr = entry->head;
            }
        }

        if (global_cache.shutting_down){
            pthread_mutex_unlock(&entry->mutex);
            return -1;
        }

        if (curr != NULL && block_offset == curr->size && curr->next != NULL){
            curr = curr->next;
            block_offset = 0;
        }

        if (curr != NULL && block_offset < curr->size){
            size_t avail = curr->size;
            pthread_mutex_unlock(&entry->mutex);

            size_t to_send = avail - block_offset;
            if (send_all(client, curr->data + block_offset, to_send) == -1){
                return -1;
            }

            block_offset += to_send;
            started = 1;
            continue;
        }

        CacheState final_state = entry->state;
        pthread_mutex_unlock(&entry->mutex);

        if (final_state == FAILED){
            if (!started){
                send_error(client, 502);
            }
            return -1;
        }

        return 0;
    }
}

static int start_download(CacheEntry *entry, const char *host, const char *port, const char *rel_path){
    ServerThreadArgs *task = malloc(sizeof(*task));
    if (task == NULL){
        return -1;
    }

    task->entry = entry;
    strcpy(task->host, host);
    strcpy(task->port, port);
    strcpy(task->rel_path, rel_path);

    pthread_t tid;
    thread_started();
    if (pthread_create(&tid, NULL, server_thread, task) != 0){
        free(task);
        thread_finished();
        return -1;
    }
    return 0;
}

static int read_request(int client, char *url){
    char buf[BUF_SIZE];
    size_t buf_len = 0;
    const char *method, *path;
    size_t method_len, path_len;
    int version;
    struct phr_header headers[HEADERS_COUNT];

    while (1){
        ssize_t n = read(client, buf + buf_len, sizeof(buf) - buf_len);

        if (n == -1 && errno == EINTR){
            continue;
        }
        if (n < 0){
            printf("read: %s\n", strerror(errno));
            return -1;
        }
        if (n == 0){
            return -1;
        }

        size_t previous = buf_len;
        buf_len += (size_t)n;
        size_t num_headers = HEADERS_COUNT;

        int parsed = phr_parse_request(buf, buf_len, &method, &method_len,
                                       &path, &path_len, &version, headers,
                                       &num_headers, previous);

        if (parsed > 0){
            break;
        }
        if (parsed == -1 || buf_len == sizeof(buf)){
            return 400;
        }
    }

    if (method_len != 3 || strncmp(method, "GET", 3) != 0){
        return 501;
    }
    if (version != 0 && version != 1){
        return 505;
    }
    if (path_len >= MAX_URL_LEN){
        return 400;
    }

    memcpy(url, path, path_len);
    url[path_len] = '\0';

    return 0;
}

int handle_client(int client){
    char url[MAX_URL_LEN];
    char host[MAX_HOST_LEN];
    char port[MAX_PORT_LEN];
    char rel_path[MAX_PATH_LEN];

    int status = read_request(client, url);
    if (status != 0){
        if (status > 0){
            send_error(client, status);
        }
        return -1;
    }

    if (parse_url(url, host, port, rel_path) == -1){
        send_error(client, 400);
        return -1;
    }

    int need_download;
    CacheEntry *entry = cache_get_or_create(&global_cache, url, &need_download);

    if (entry == NULL){
        send_error(client, 500);
        return -1;
    }

    if (need_download && start_download(entry, host, port, rel_path) == -1){
        cache_release_writer(&global_cache, entry, FAILED);
        cache_release_reader(&global_cache, entry);
        send_error(client, 500);
        return -1;
    }

    int res = serve_from_cache(client, entry);
    cache_release_reader(&global_cache, entry);
    return res;
}

void *client_thread(void *arg){
    pthread_detach(pthread_self());
    int client = (int)(intptr_t)arg;

    handle_client(client);
    close(client);
    notify_fd_released(1);

    thread_finished();
    return NULL;
}

static size_t parse_positive(const char *arg, size_t max){
    if (*arg < '0' || *arg > '9'){
        return 0;
    }

    char *end;
    errno = 0;
    unsigned long long value = strtoull(arg, &end, 10);
    if (errno || *end != '\0' || value > max){
        return 0;
    }
    return (size_t)value;
}

static int create_server_socket(uint16_t port){
    int server = socket(AF_INET, SOCK_STREAM, 0);
    if (server == -1){
        printf("socket: %s\n", strerror(errno));
        return -1;
    }

    int opt = 1;
    if (setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) == -1){
        printf("setsockopt: %s\n", strerror(errno));
        close(server);
        return -1;
    }

    struct sockaddr_in param = {0};
    param.sin_family = AF_INET;
    param.sin_port = htons(port);
    param.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(server, (struct sockaddr *)&param, sizeof(param)) == -1){
        printf("bind: %s\n", strerror(errno));
        close(server);
        return -1;
    }

    if (listen(server, SOMAXCONN) == -1){
        printf("listen: %s\n", strerror(errno));
        close(server);
        return -1;
    }

    return server;
}

static void accept_clients(int server){
    while (!stop_requested){
        pthread_mutex_lock(&lock);
        unsigned long prev_released = released_fds;
        pthread_mutex_unlock(&lock);

        int client = accept(server, NULL, NULL);
        if (stop_requested){
            if (client != -1){
                close(client);
            }
            break;
        }

        if (client == -1 && (errno == ENFILE || errno == EMFILE)){
            pthread_mutex_lock(&lock);

            while (active_clients > 0 &&
                   released_fds == prev_released &&
                   !stop_requested){
                pthread_cond_wait(&fd_limit, &lock);
            }

            pthread_mutex_unlock(&lock);
            continue;
        }
        else if (client == -1){
            if (errno == EINTR){
                continue;
            }
            printf("accept: %s\n", strerror(errno));
            continue;
        }

        pthread_mutex_lock(&lock);
        active_clients++;
        pthread_mutex_unlock(&lock);

        thread_started();

        pthread_t tid;
        int err = pthread_create(&tid, NULL, client_thread, (void *)(intptr_t)client);

        if (err != 0){
            printf("pthread_create: %s\n", strerror(err));
            send_error(client, 500);
            close(client);
            notify_fd_released(1);
            thread_finished();
        }
    }
}

static int wait_for_threads(void){
    pthread_mutex_lock(&lock);

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += SHUTDOWN_TIMEOUT_SEC;

    while (total_active_threads > 0){
        int err = pthread_cond_timedwait(&all_threads_done, &lock, &ts);

        if (err != 0 && total_active_threads > 0){
            printf("Ошибка ожидания потоков: %s\n", strerror(err));
            pthread_mutex_unlock(&lock);
            return -1;
        }
    }

    pthread_mutex_unlock(&lock);
    return 0;
}

int main(int argc, char **argv){
    int err;
    int server;

    if (argc > 3){
        printf("Слишком много аргументов. Запуск: %s [port] [cache_size_mb]\n", argv[0]);
        return 1;
    }

    size_t port = argc > 1 ? parse_positive(argv[1], UINT16_MAX) : DEFAULT_PORT;
    size_t cache_mb = argc > 2 ? parse_positive(argv[2], SIZE_MAX / MIB) : DEFAULT_CACHE_MB;
    if (!port){
        printf("Порт должен быть целым числом от 1 до 65535.\n");
        return 1;
    }
    if (!cache_mb){
        printf("Размер кэша должен быть целым числом от 1 до %zu МиБ.\n", SIZE_MAX / MIB);
        return 1;
    }

    SignalThreadArgs signal_args;
    sigemptyset(&signal_args.signals);
    sigaddset(&signal_args.signals, SIGINT);
    sigaddset(&signal_args.signals, SIGTERM);
    err = pthread_sigmask(SIG_BLOCK, &signal_args.signals, NULL);
    if (err != 0){
        printf("pthread_sigmask: %s\n", strerror(err));
        return 1;
    }

    server = create_server_socket((uint16_t)port);
    if (server == -1){
        return 1;
    }

    if (cache_init(&global_cache, cache_mb * MIB) != 0){
        printf("Ошибка инициализации кэша\n");
        close(server);
        return 1;
    }

    pthread_t gc_tid;
    err = pthread_create(&gc_tid, NULL, gc_thread, &global_cache);
    if (err != 0){
        printf("pthread_create (gc_thread): %s\n", strerror(err));
        cache_destroy(&global_cache);
        close(server);
        return 1;
    }

    pthread_t signal_tid;
    signal_args.server = server;
    err = pthread_create(&signal_tid, NULL, signal_thread, &signal_args);
    if (err != 0){
        printf("pthread_create (signal_thread): %s\n", strerror(err));
        cache_shutdown(&global_cache);
        pthread_join(gc_tid, NULL);
        cache_destroy(&global_cache);
        close(server);
        return 1;
    }

    accept_clients(server);

    pthread_join(signal_tid, NULL);
    close(server);

    printf("\nЗавершение работы прокси...\n");
    cache_shutdown(&global_cache);
    pthread_join(gc_tid, NULL);

    if (wait_for_threads() == -1){
        return 1;
    }
    cache_destroy(&global_cache);
    printf("Ресурсы освобождены. Прокси остановлен.\n");

    return 0;
}

