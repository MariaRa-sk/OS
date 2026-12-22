#include <arpa/inet.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define PROXY_PORT 18080
#define FILE_SIZE 4096
#define LARGE_FILE_SIZE (640 * 1024)
#define FROM_SERVER 0
#define FROM_CACHE 1

static int server_fd;
static int server_port;
static char data[LARGE_FILE_SIZE];

static int start_server(void){
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd == -1){
        return -1;
    }

    socklen_t len = sizeof(addr);
    if (bind(server_fd, (struct sockaddr *)&addr, len) == -1 ||
        getsockname(server_fd, (struct sockaddr *)&addr, &len) == -1 ||
        listen(server_fd, 5) == -1){
        close(server_fd);
        return -1;
    }

    server_port = ntohs(addr.sin_port);
    return 0;
}

static int send_all(int fd, const char *buf, int size){
    int sent = 0;
    while (sent < size){
        int n = send(fd, buf + sent, size - sent, MSG_NOSIGNAL);
        if (n <= 0){
            return -1;
        }
        sent += n;
    }
    return 0;
}

static int send_request(const char *path){
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(PROXY_PORT);

    int client = socket(AF_INET, SOCK_STREAM, 0);
    if (client == -1){
        return -1;
    }

    char request[256];
    int len = snprintf(request, sizeof(request),
                       "GET http://127.0.0.1:%d/%s HTTP/1.0\r\n\r\n", server_port, path);

    if (connect(client, (struct sockaddr *)&addr, sizeof(addr)) == -1 ||
        send_all(client, request, len) == -1){
        close(client);
        return -1;
    }
    return client;
}

static int read_headers(int fd, char *buf, int size){
    for (int i = 0; i < size - 1; i++){
        if (recv(fd, buf + i, 1, 0) != 1){
            return -1;
        }
        if (i >= 3 && memcmp(buf + i - 3, "\r\n\r\n", 4) == 0){
            buf[i + 1] = '\0';
            return 0;
        }
    }
    return -1;
}

static int send_response_headers(const char *path, int status, int size){
    int server = accept(server_fd, NULL, NULL);
    if (server == -1){
        return -1;
    }

    char request[512], expected[128];
    snprintf(expected, sizeof(expected), "GET /%s HTTP/1.0\r\n", path);
    if (read_headers(server, request, sizeof(request)) == -1 ||
        strncmp(request, expected, strlen(expected)) != 0){
        close(server);
        return -1;
    }

    char response[256];
    int len = snprintf(response, sizeof(response),
                       "HTTP/1.0 %d Response\r\n"
                       "Content-Type: application/octet-stream\r\n"
                       "Content-Length: %d\r\n\r\n", status, size);

    if (send_all(server, response, len) == -1){
        close(server);
        return -1;
    }
    return server;
}

static int check_headers(int client, int status){
    char headers[512];
    int actual;
    if (read_headers(client, headers, sizeof(headers)) == -1 ||
        sscanf(headers, "HTTP/1.0 %d", &actual) != 1 || actual != status){
        return -1;
    }
    if (status == 200 && strstr(headers, "Content-Type: application/octet-stream\r\n") == NULL){
        return -1;
    }
    return 0;
}

static int check_data(int client, const char *expected, int size){
    char buf[4096];
    int received = 0;
    while (received < size){
        int left = size - received;
        int n = recv(client, buf, left < 4096 ? left : 4096, 0);
        if (n <= 0 || memcmp(buf, expected + received, n) != 0){
            return -1;
        }
        received += n;
    }
    return 0;
}

static int check_request(const char *path, int status, int size, int source){
    int client = send_request(path);
    if (client == -1){
        return -1;
    }

    if (source == FROM_SERVER){
        int server = send_response_headers(path, status, size);
        if (server == -1 || send_all(server, data, size) == -1){
            return -1;
        }
        close(server);
    }

    char byte;
    if (check_headers(client, status) == -1 || check_data(client, data, size) == -1 ||
        recv(client, &byte, 1, 0) != 0){
        return -1;
    }
    close(client);
    return 0;
}

static int test_get(void){
    printf("Тест 1. GET и MIME-тип\n");
    return check_request("file", 200, FILE_SIZE, FROM_SERVER);
}

static int test_cache_hit(void){
    printf("Тест 2. Повторный запрос из кэша\n");
    if (check_request("cached", 200, FILE_SIZE, FROM_SERVER) == -1){
        return -1;
    }
    return check_request("cached", 200, FILE_SIZE, FROM_CACHE);
}

static int test_two_clients(void){
    printf("Тест 3. Два клиента и одна загрузка\n");
    int first = send_request("slow");
    if (first == -1){
        return -1;
    }

    int server = send_response_headers("slow", 200, FILE_SIZE);
    int half = FILE_SIZE / 2;
    if (server == -1 || send_all(server, data, half) == -1 ||
        check_headers(first, 200) == -1 || check_data(first, data, half) == -1){
        return -1;
    }

    int second = send_request("slow");
    if (second == -1 || check_headers(second, 200) == -1 ||
        check_data(second, data, half) == -1){
        return -1;
    }
    close(first);

    if (send_all(server, data + half, FILE_SIZE - half) == -1){
        return -1;
    }
    close(server);

    int result = check_data(second, data + half, FILE_SIZE - half);
    close(second);
    return result;
}

static int test_not_found(void){
    printf("Тест 4. Ответ 404 не сохраняется в кэше\n");
    if (check_request("missing", 404, FILE_SIZE, FROM_SERVER) == -1){
        return -1;
    }
    return check_request("missing", 404, FILE_SIZE, FROM_SERVER);
}

static int test_eviction(void){
    printf("Тест 5. Вытеснение записи из кэша\n");
    if (check_request("large1", 200, LARGE_FILE_SIZE, FROM_SERVER) == -1 ||
        check_request("large2", 200, LARGE_FILE_SIZE, FROM_SERVER) == -1 ||
        check_request("large2", 200, LARGE_FILE_SIZE, FROM_CACHE) == -1){
        return -1;
    }
    return check_request("large1", 200, LARGE_FILE_SIZE, FROM_SERVER);
}

static int test_oversized_response(void){
    printf("Тест 6. Превышение лимита кэша\n");
    int client = send_request("huge");
    if (client == -1){
        return -1;
    }
    int server = send_response_headers("huge", 200, 2 * 1024 * 1024);
    if (server == -1){
        return -1;
    }
    close(server);

    if (check_headers(client, 502) == -1){
        return -1;
    }
    close(client);
    return check_request("small", 200, FILE_SIZE, FROM_SERVER);
}

int main(void){
    if (start_server() == -1){
        printf("Не удалось запустить тестовый сервер\n");
        return 1;
    }

    for (int i = 0; i < LARGE_FILE_SIZE; i++){
        data[i] = i % 127;
    }

    if (test_get() == -1 || test_cache_hit() == -1 ||
        test_two_clients() == -1 || test_not_found() == -1 ||
        test_eviction() == -1 || test_oversized_response() == -1){
        printf("Тест не пройден\n");
        return 1;
    }

    close(server_fd);
    printf("Все тесты пройдены\n");
    return 0;
}
