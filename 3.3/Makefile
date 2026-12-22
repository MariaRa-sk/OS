CFLAGS ?= -Wall

proxy: proxy.c cache.c cache.h picohttpparser.c picohttpparser.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread proxy.c cache.c picohttpparser.c $(LDFLAGS) $(LDLIBS) -o $@

test_threads: test_threads.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $< $(LDFLAGS) $(LDLIBS) -o $@

.PHONY: test
test: proxy test_threads
	@./proxy 18080 1 & pid=$$!; \
	trap 'kill -TERM $$pid 2>/dev/null; wait $$pid' EXIT; \
	sleep 1; \
	kill -0 $$pid 2>/dev/null && timeout 15 ./test_threads
