#include "my_sem.h"
#include <errno.h>
#include <limits.h>

int my_sem_init(my_sem_t *sem, unsigned long value){
    int err;

    if (sem == NULL){
        errno = EINVAL;
        return -1;
    }

    err = pthread_mutex_init(&sem->m, NULL);
    if (err != 0){
        errno = err;
        return -1;
    }

    err = pthread_cond_init(&sem->c, NULL);
    if (err != 0){
        pthread_mutex_destroy(&sem->m);
        errno = err;
        return -1;
    }
    sem->value = value;
    return 0;
}

int my_sem_wait(my_sem_t *sem){
    int err;

    if (sem == NULL){
        errno = EINVAL;
        return -1;
    }

    err = pthread_mutex_lock(&sem->m);
    if (err != 0){
        errno = err;
        return -1;
    }

    while(sem->value == 0){
        err = pthread_cond_wait(&sem->c, &sem->m);
        if (err != 0){
            errno = err;
            pthread_mutex_unlock(&sem->m);
            return -1;
        }
    }

    sem->value--;

    pthread_mutex_unlock(&sem->m);
    return 0;
}

int my_sem_post(my_sem_t *sem){
    int err;

    if (sem == NULL){
        errno = EINVAL;
        return -1;
    }

    err = pthread_mutex_lock(&sem->m);
    if (err != 0){
        errno = err;
        return -1;
    }

    if (sem->value == ULONG_MAX){
        pthread_mutex_unlock(&sem->m);
        errno = EOVERFLOW;
        return -1;
    }
    sem->value++;

    pthread_cond_signal(&sem->c);
    pthread_mutex_unlock(&sem->m);
    return 0;
}

int my_sem_destroy(my_sem_t *sem){
    int err;

    if (sem == NULL){
        errno = EINVAL;
        return -1;
    }

    err = pthread_cond_destroy(&sem->c);
    if (err != 0){
        errno = err;
        return -1;
    }
    
    err = pthread_mutex_destroy(&sem->m);
    if (err != 0){
        errno = err;
        return -1;
    }

    return 0;
}
