CC = gcc
CFLAGS = -Wall -pthread
LDFLAGS = -pthread

all: sem_test

my_sem.o: my_sem.c my_sem.h
	$(CC) $(CFLAGS) -c my_sem.c -o my_sem.o

sem_test: sem_test.c my_sem.o
	$(CC) $(CFLAGS) sem_test.c my_sem.o -o sem_test $(LDFLAGS)

clean:
	rm -f *.o sem_test