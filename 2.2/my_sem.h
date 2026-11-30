#ifndef MY_SEM_H
#define MY_SEM_H

#include <pthread.h>

typedef struct my_sem_t {
    unsigned long value;
    pthread_mutex_t m;
    pthread_cond_t  c;
} my_sem_t;

int my_sem_init(my_sem_t *sem, unsigned long value);
int my_sem_wait(my_sem_t *sem);
int my_sem_post(my_sem_t *sem);
int my_sem_destroy(my_sem_t *sem);

#endif
