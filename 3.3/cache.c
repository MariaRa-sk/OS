#include "cache.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SPACE_WAIT_TIMEOUT_SEC 1

static void free_blocks(CacheBlock *head){
    while (head != NULL){
        CacheBlock *next = head->next;
        free(head);
        head = next;
    }
}

static CacheEntry *cache_entry_create(const char *url){
    CacheEntry *entry = calloc(1, sizeof(CacheEntry));
    if (entry == NULL){
        return NULL;
    }

    entry->url = strdup(url);
    if (entry->url == NULL){
        free(entry);
        return NULL;
    }

    entry->state = LOADING;
    entry->last_access = time(NULL);

    pthread_mutex_init(&entry->mutex, NULL);
    pthread_cond_init(&entry->data_ready, NULL);

    return entry;
}

static void cache_entry_destroy(CacheEntry *entry){
    if (entry == NULL){
        return;
    }
    free_blocks(entry->head);
    free(entry->url);
    pthread_mutex_destroy(&entry->mutex);
    pthread_cond_destroy(&entry->data_ready);
    free(entry);
}

static void cache_unlink(Cache *cache, CacheEntry *target){
    CacheEntry **curr = &cache->head;
    while (*curr != NULL){
        if (*curr == target){
            *curr = target->next;
            target->next = NULL;
            return;
        }
        curr = &(*curr)->next;
    }
}

int cache_init(Cache *cache, size_t max_size){
    if (cache == NULL){
        return -1;
    }
    memset(cache, 0, sizeof(*cache));
    cache->max_size = max_size;

    pthread_mutex_init(&cache->mutex, NULL);
    pthread_cond_init(&cache->space_available, NULL);
    pthread_cond_init(&cache->gc_needed, NULL);

    return 0;
}

void cache_shutdown(Cache *cache){
    if (cache == NULL){
        return;
    }
    pthread_mutex_lock(&cache->mutex);
    cache->shutting_down = 1;
    pthread_cond_broadcast(&cache->gc_needed);
    pthread_cond_broadcast(&cache->space_available);

    CacheEntry *curr = cache->head;
    while (curr != NULL){
        pthread_mutex_lock(&curr->mutex);
        pthread_cond_broadcast(&curr->data_ready);
        pthread_mutex_unlock(&curr->mutex);
        curr = curr->next;
    }
    pthread_mutex_unlock(&cache->mutex);
}

void cache_destroy(Cache *cache){
    if (cache == NULL){
        return;
    }
    pthread_mutex_lock(&cache->mutex);
    CacheEntry *curr = cache->head;
    while (curr != NULL){
        CacheEntry *next = curr->next;
        cache_entry_destroy(curr);
        curr = next;
    }
    cache->head = NULL;
    cache->current_size = 0;
    pthread_mutex_unlock(&cache->mutex);

    pthread_mutex_destroy(&cache->mutex);
    pthread_cond_destroy(&cache->space_available);
    pthread_cond_destroy(&cache->gc_needed);
}

static CacheEntry *cache_find(Cache *cache, const char *url){
    CacheEntry *curr = cache->head;
    while (curr != NULL){
        if (strcmp(curr->url, url) == 0){
            return curr;
        }
        curr = curr->next;
    }
    return NULL;
}

CacheEntry *cache_get_or_create(Cache *cache, const char *url, int *need_download){
    pthread_mutex_lock(&cache->mutex);
    if (cache->shutting_down){
        pthread_mutex_unlock(&cache->mutex);
        return NULL;
    }

    CacheEntry *entry = cache_find(cache, url);
    if (entry != NULL){
        pthread_mutex_lock(&entry->mutex);
        if (entry->state == COMPLETE || entry->state == LOADING){
            entry->readers++;
            entry->last_access = time(NULL);
            *need_download = 0;
            pthread_mutex_unlock(&entry->mutex);
            pthread_mutex_unlock(&cache->mutex);
            return entry;
        }
        pthread_mutex_unlock(&entry->mutex);
    }

    CacheEntry *new_entry = cache_entry_create(url);
    if (new_entry == NULL){
        pthread_mutex_unlock(&cache->mutex);
        return NULL;
    }

    new_entry->state = LOADING;
    new_entry->readers = 1;
    new_entry->writer_active = 1;
    new_entry->next = cache->head;
    cache->head = new_entry;

    *need_download = 1;
    pthread_mutex_unlock(&cache->mutex);
    return new_entry;
}

static int has_evictable_entries_locked(Cache *cache){
    CacheEntry *curr = cache->head;
    while (curr != NULL){
        pthread_mutex_lock(&curr->mutex);
        int evictable = (curr->state == COMPLETE && curr->readers == 0 && !curr->writer_active);
        pthread_mutex_unlock(&curr->mutex);
        if (evictable){
            return 1;
        }
        curr = curr->next;
    }
    return 0;
}

static int reserve_space(Cache *cache, CacheEntry *entry, size_t len){
    pthread_mutex_lock(&cache->mutex);
    pthread_mutex_lock(&entry->mutex);
    int too_large = len > cache->max_size - entry->total_size;
    pthread_mutex_unlock(&entry->mutex);

    if (too_large){
        pthread_mutex_unlock(&cache->mutex);
        printf("Ответ превышает лимит кэша (%zu байт): %s\n", cache->max_size, entry->url);
        return -1;
    }

    if (len > cache->max_size - cache->current_size){
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += SPACE_WAIT_TIMEOUT_SEC;

        while (!cache->shutting_down && len > cache->max_size - cache->current_size){
            if (has_evictable_entries_locked(cache)){
                cache->gc_requested = 1;
                pthread_cond_signal(&cache->gc_needed);
            }
            int err = pthread_cond_timedwait(&cache->space_available, &cache->mutex, &deadline);
            if (err && len > cache->max_size - cache->current_size){
                pthread_mutex_unlock(&cache->mutex);
                printf("Не удалось дождаться места в кэше: %s (%s)\n", entry->url, strerror(err));
                return -1;
            }
        }
    }

    if (cache->shutting_down){
        pthread_mutex_unlock(&cache->mutex);
        return -1;
    }
    cache->current_size += len;
    pthread_mutex_unlock(&cache->mutex);
    return 0;
}

int cache_append_block(Cache *cache, CacheEntry *entry, const char *data, size_t len){
    if (len == 0){
        return 0;
    }
    if (reserve_space(cache, entry, len) != 0){
        return -1;
    }

    pthread_mutex_lock(&entry->mutex);
    size_t offset = 0;
    while (offset < len){
        if (entry->tail == NULL || entry->tail->size == BLOCK_SIZE){
            pthread_mutex_unlock(&entry->mutex);
            CacheBlock *block = malloc(sizeof(CacheBlock));
            if (block == NULL){
                pthread_mutex_lock(&cache->mutex);
                cache->current_size -= len - offset;
                pthread_cond_broadcast(&cache->space_available);
                pthread_mutex_unlock(&cache->mutex);
                return -1;
            }
            block->size = 0;
            block->next = NULL;

            pthread_mutex_lock(&entry->mutex);

            if (entry->tail == NULL){
                entry->head = block;
            }
            else{
                entry->tail->next = block;
            }
            entry->tail = block;
        }

        size_t space = BLOCK_SIZE - entry->tail->size;
        size_t to_copy = (len - offset < space) ? (len - offset) : space;

        memcpy(entry->tail->data + entry->tail->size, data + offset, to_copy);
        entry->tail->size += to_copy;
        entry->total_size += to_copy;
        offset += to_copy;
    }

    pthread_cond_broadcast(&entry->data_ready);
    pthread_mutex_unlock(&entry->mutex);
    return 0;
}

static int cache_entry_unused(Cache *cache, CacheEntry *entry){
    if (entry->readers != 0 || entry->writer_active){
        return 0;
    }

    int destroy = entry->state != COMPLETE;
    if (destroy){
        cache->current_size -= entry->total_size;
    }
    pthread_cond_broadcast(&cache->space_available);
    return destroy;
}

void cache_release_reader(Cache *cache, CacheEntry *entry){
    if (entry == NULL){
        return;
    }

    pthread_mutex_lock(&cache->mutex);
    pthread_mutex_lock(&entry->mutex);

    entry->readers--;
    int destroy = cache_entry_unused(cache, entry);
    pthread_mutex_unlock(&entry->mutex);
    pthread_mutex_unlock(&cache->mutex);
    if (destroy){
        cache_entry_destroy(entry);
    }
}

void cache_release_writer(Cache *cache, CacheEntry *entry, CacheState final_state){
    if (entry == NULL){
        return;
    }

    pthread_mutex_lock(&cache->mutex);
    pthread_mutex_lock(&entry->mutex);

    entry->state = final_state;
    entry->writer_active = 0;
    pthread_cond_broadcast(&entry->data_ready);

    if (final_state != COMPLETE){
        cache_unlink(cache, entry);
    }
    int destroy = cache_entry_unused(cache, entry);
    pthread_mutex_unlock(&entry->mutex);
    pthread_mutex_unlock(&cache->mutex);
    if (destroy){
        cache_entry_destroy(entry);
    }
}

void *gc_thread(void *arg){
    Cache *cache = (Cache *)arg;
    pthread_mutex_lock(&cache->mutex);
    while (1){
        while (!cache->gc_requested && !cache->shutting_down){
            pthread_cond_wait(&cache->gc_needed, &cache->mutex);
        }
        if (cache->shutting_down){
            break;
        }
        cache->gc_requested = 0;

        CacheEntry *victim = NULL;
        CacheEntry *curr = cache->head;
        while (curr != NULL){
            pthread_mutex_lock(&curr->mutex);
            if (curr->state == COMPLETE && curr->readers == 0 && !curr->writer_active){
                if (victim == NULL || curr->last_access < victim->last_access){
                    victim = curr;
                }
            }
            pthread_mutex_unlock(&curr->mutex);
            curr = curr->next;
        }
        if (victim != NULL){
            cache_unlink(cache, victim);
            cache->current_size -= victim->total_size;
            pthread_cond_broadcast(&cache->space_available);
            pthread_mutex_unlock(&cache->mutex);
            cache_entry_destroy(victim);
            pthread_mutex_lock(&cache->mutex);
        }
    }
    pthread_mutex_unlock(&cache->mutex);
    return NULL;
}

