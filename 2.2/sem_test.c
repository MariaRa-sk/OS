#include "my_sem.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>

#define GREEN "\033[32m"
#define RED "\033[31m"
#define RESET "\033[0m"

int check(int condition){
    if (condition){
        return 0;
    } 
    else{
        return -1;
    }
}

int test_null(void){
    if (check(my_sem_init(NULL, 0) == -1 && errno == EINVAL)){
        return -1;
    }
    if (check(my_sem_wait(NULL) == -1 && errno == EINVAL)){
        return -1;
    }
    if (check(my_sem_post(NULL) == -1 && errno == EINVAL)){
        return -1;
    }
    if (check(my_sem_destroy(NULL) == -1 && errno == EINVAL)){
        return -1;
    }
    return 0;
}

int test_basic(void){
    my_sem_t s;
    if (check(my_sem_init(&s, 1) == 0)){
        return -1;
    }
    if (check(s.value == 1)){
        return -1;
    }
    if (check(my_sem_wait(&s) == 0)){
        return -1;
    } 
    if (check(s.value == 0)){
        return -1;
    }
    if (check(my_sem_post(&s) == 0)){
        return -1;
    }
    if (check(s.value == 1)){
        return -1;
    }
    if (check(my_sem_wait(&s) == 0)){
        return -1;
    }
    if (check(s.value == 0)){
        return -1;
    }
    if (check(my_sem_destroy(&s) == 0)){
        return -1;
    }
    return 0;
}

int test_big_counter(void){
    my_sem_t s;
    unsigned long value = ULONG_MAX - 1;
    if (check(my_sem_init(&s, value) == 0)){
        return -1;
    }
    if (check(s.value == ULONG_MAX - 1)){
        return -1;
    }
    if (check(my_sem_post(&s) == 0)){
        return -1;
    }
    if (check(s.value == ULONG_MAX)){
        return -1;
    }
    if (check(my_sem_destroy(&s) == 0)){
        return -1;
    }
    return 0;
}

int test_overflow(void){
    my_sem_t s;
    if (check(my_sem_init(&s, ULONG_MAX) == 0)){
        return -1;
    }
    if (check(s.value == ULONG_MAX)){
        return -1;
    }
    if (check(my_sem_post(&s) == -1 && errno == EOVERFLOW)){
        return -1;
    }
    if (check(s.value == ULONG_MAX)){
        return -1;
    }
    if (check(my_sem_destroy(&s) == 0)){
        return -1;
    }
    return 0;
}

int main(void) {
    if (test_null() == 0){
       printf(GREEN "Test 1 PASSED\n" RESET); 
    }
    else{
        printf(RED "Test 1 FAILED\n" RESET);
    }


    if (test_basic() == 0){
        printf(GREEN "Test 2 PASSED\n" RESET);
    }
    else{
        printf(RED "Test 2 FAILED\n" RESET);
    }


    if (test_big_counter() == 0){
        printf(GREEN "Test 3 PASSED\n" RESET);
    } 
    else{
        printf(RED "Test 3 FAILED\n" RESET);
    }


    if (test_overflow() == 0){
        printf(GREEN "Test 4 PASSED\n" RESET);
    }
    else{
        printf(RED "Test 4 FAILED\n" RESET);
    }
    return 0;
}
