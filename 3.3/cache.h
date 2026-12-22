#ifndef CACHE_H
#define CACHE_H

#include <stddef.h>
#include <stdatomic.h>
#include <pthread.h>
#include <time.h>

#define BLOCK_SIZE 65536

typedef enum CacheState{
    COMPLETE,
    LOADING,
    FAILED,
    NON_CACHEABLE,
} CacheState;

typedef struct CacheBlock{
    char data[BLOCK_SIZE];
    size_t size;
    struct CacheBlock *next;
} CacheBlock;

typedef struct CacheEntry{
    char *url;
    CacheBlock *head;
    CacheBlock *tail;
    size_t total_size;
    CacheState state;
    time_t last_access;
    int readers;
    int writer_active;
    pthread_mutex_t mutex;
    pthread_cond_t data_ready;
    struct CacheEntry *next;
} CacheEntry;

typedef struct Cache{
    CacheEntry *head;
    size_t current_size;
    size_t max_size;
    int gc_requested;
    atomic_int shutting_down;
    pthread_mutex_t mutex;
    pthread_cond_t space_available;
    pthread_cond_t gc_needed;
} Cache;

int cache_init(Cache *cache, size_t max_size);
void cache_shutdown(Cache *cache);
void cache_destroy(Cache *cache);

CacheEntry *cache_get_or_create(Cache *cache, const char *url, int *need_download);
int cache_append_block(Cache *cache, CacheEntry *entry, const char *data, size_t len);
void cache_release_reader(Cache *cache, CacheEntry *entry);
void cache_release_writer(Cache *cache, CacheEntry *entry, CacheState final_state);

void *gc_thread(void *arg);

#endif
