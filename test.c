#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "queue.h"

#define TEST_CHECK(cond) do { \
    if(!(cond)) { \
        fprintf(stderr, "test failed at line %d: %s\n", __LINE__, #cond); \
        abort(); \
    } \
} while(0)

#define BUFFER_SIZE (getpagesize())
#define NUM_THREADS (8)
#define MESSAGES_PER_THREAD (getpagesize() * 2)

typedef struct {
    queue_t *q;
    size_t count;
    size_t sum;
    size_t xorsum;
} consumer_result_t;

void *consumer_loop(void *arg) {
    consumer_result_t *res = (consumer_result_t *) arg;
    size_t count = 0;
    size_t sum = 0;
    size_t xorsum = 0;
    size_t i;
    for(i = 0; i < MESSAGES_PER_THREAD; i++){
        size_t x = 0;
        size_t len = queue_get(res->q, (uint8_t *) &x, sizeof(size_t));
        TEST_CHECK(len == sizeof(size_t));
        sum += x;
        xorsum ^= x;
        count++;
    }
    res->count = count;
    res->sum = sum;
    res->xorsum = xorsum;
    return (void *) count;
}

void *publisher_loop(void *arg) {
    queue_t *q = (queue_t *) arg;
    size_t i;
    for(i = 0; i < NUM_THREADS * MESSAGES_PER_THREAD; i++){
        queue_put(q, (uint8_t *) &i, sizeof(size_t));
    }
    return (void *) i;
}

static void test_variable_wraparound(void) {
    const size_t page = (size_t) getpagesize();
    const size_t lens[] = { 0, 1, 7, 8, 9, 15, 16, 63, 64, 255, 512, 1024, page - 16 };
    const size_t n_lens = sizeof(lens) / sizeof(lens[0]);
    uint8_t *in_buf = (uint8_t *) malloc(page);
    uint8_t *out_buf = (uint8_t *) malloc(page);
    TEST_CHECK(in_buf != NULL && out_buf != NULL);

    queue_t q;
    queue_init(&q, page);

    for(size_t round = 0; round < 6; round++) {
        for(size_t i = 0; i < n_lens; i++) {
            size_t len = lens[i];
            for(size_t b = 0; b < len; b++) {
                in_buf[b] = (uint8_t) ((round * 131 + i * 17 + b) & 0xffU);
            }
            queue_put(&q, in_buf, len);
            size_t got = queue_get(&q, out_buf, page);
            TEST_CHECK(got == len);
            if(len > 0) {
                TEST_CHECK(memcmp(in_buf, out_buf, len) == 0);
            }
        }
    }

    queue_destroy(&q);
    free(in_buf);
    free(out_buf);
}

typedef struct {
    queue_t *q;
    size_t max_len;
    size_t small_seen;
    size_t large_seen;
} oversized_arg_t;

static void *oversized_producer(void *arg) {
    queue_t *q = (queue_t *) arg;
    uint8_t buf[128];
    for(size_t i = 0; i < 200; i++) {
        size_t len = (i & 1) ? 128 : 8;
        memcpy(buf, &i, sizeof(i));
        for(size_t b = sizeof(i); b < len; b++) {
            buf[b] = (uint8_t) ((i + b) & 0xffU);
        }
        queue_put(q, buf, len);
    }
    size_t poison = (size_t) -1;
    for(int k = 0; k < 3; k++) {
        queue_put(q, (uint8_t *) &poison, sizeof(poison));
    }
    return NULL;
}

static void *oversized_consumer(void *arg) {
    oversized_arg_t *a = (oversized_arg_t *) arg;
    uint8_t buf[128];
    for(;;) {
        size_t got = queue_get(a->q, buf, a->max_len);
        TEST_CHECK(got <= a->max_len && got >= sizeof(size_t));
        size_t id = 0;
        memcpy(&id, buf, sizeof(id));
        if(id == (size_t) -1) {
            break;
        }
        size_t exp_len = (id & 1) ? 128 : 8;
        TEST_CHECK(got == exp_len);
        for(size_t b = sizeof(id); b < got; b++) {
            TEST_CHECK(buf[b] == (uint8_t) ((id + b) & 0xffU));
        }
        if(got == 8) a->small_seen++;
        else a->large_seen++;
    }
    return NULL;
}

typedef struct {
    queue_t *q;
    size_t want;
    size_t got;
} baton_cons_arg_t;

static void *baton_consumer(void *arg) {
    baton_cons_arg_t *a = (baton_cons_arg_t *) arg;
    for(size_t i = 0; i < a->want; i++) {
        size_t v = 0;
        size_t len = queue_get(a->q, (uint8_t *) &v, sizeof(v));
        TEST_CHECK(len == sizeof(v));
        a->got++;
    }
    return NULL;
}

typedef struct {
    queue_t *q;
    size_t len;
    uint8_t tag;
} write_prod_arg_t;

static void *write_producer(void *arg) {
    write_prod_arg_t *a = (write_prod_arg_t *) arg;
    uint8_t buf[2048];
    memset(buf, a->tag, a->len);
    queue_put(a->q, buf, a->len);
    return NULL;
}

static void test_oversized_waiters(void) {
    queue_t q;
    queue_init(&q, (size_t) getpagesize());

    oversized_arg_t s1 = { &q, 16, 0, 0 };
    oversized_arg_t s2 = { &q, 16, 0, 0 };
    oversized_arg_t lg = { &q, 256, 0, 0 };
    pthread_t prod, t1, t2, t3;

    pthread_create(&t1, NULL, oversized_consumer, &s1);
    pthread_create(&t2, NULL, oversized_consumer, &s2);
    pthread_create(&t3, NULL, oversized_consumer, &lg);
    pthread_create(&prod, NULL, oversized_producer, &q);

    pthread_join(prod, NULL);
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    pthread_join(t3, NULL);

    TEST_CHECK(s1.large_seen == 0 && s2.large_seen == 0);
    TEST_CHECK(lg.large_seen == 100);
    TEST_CHECK(s1.small_seen + s2.small_seen + lg.small_seen == 100);

    queue_destroy(&q);

    // Deterministic check: producer blocked on full queue ahead of a small consumer blocked on oversized head
    const size_t page = (size_t) getpagesize();
    queue_init(&q, page);
    uint8_t big[128];
    memset(big, 0x55, sizeof(big));
    queue_put(&q, big, sizeof(big));
    size_t small_msg = 0x1234;
    queue_put(&q, (uint8_t *) &small_msg, sizeof(small_msg));
    size_t used = (sizeof(big) + sizeof(size_t)) + (sizeof(small_msg) + sizeof(size_t));
    uint8_t pad[64];
    memset(pad, 0x22, sizeof(pad));
    size_t pad_count = 0;
    while(page - used >= sizeof(pad) + sizeof(size_t)) {
        queue_put(&q, pad, sizeof(pad));
        used += sizeof(pad) + sizeof(size_t);
        pad_count++;
    }
    size_t rem_len = 0;
    if(page - used >= sizeof(size_t)) {
        rem_len = page - used - sizeof(size_t);
        queue_put(&q, pad, rem_len);
        pad_count++;
    }

    write_prod_arg_t p_wait = { &q, 2048, 0x77 };
    pthread_t tp, ts;
    pthread_create(&tp, NULL, write_producer, &p_wait);
    for(;;) {
        pthread_mutex_lock(&q.lock);
        unsigned int w = q.writeable_waiters;
        pthread_mutex_unlock(&q.lock);
        if(w == 1) break;
        usleep(100);
    }

    baton_cons_arg_t small_cons = { &q, 1, 0 };
    pthread_create(&ts, NULL, baton_consumer, &small_cons);
    for(;;) {
        pthread_mutex_lock(&q.lock);
        unsigned int ow = q.oversized_waiters;
        pthread_mutex_unlock(&q.lock);
        if(ow == 1) break;
        usleep(100);
    }

    // Pop the single oversized head message: frees 136 B (too small for p_wait), exposes small_msg for ts
    uint8_t out[2048];
    TEST_CHECK(queue_get(&q, out, sizeof(out)) == sizeof(big));
    pthread_join(ts, NULL);
    TEST_CHECK(small_cons.got == 1);

    // Drain remaining fillers and p_wait's 2048 B message
    for(size_t i = 0; i < pad_count; i++) {
        size_t got = queue_get(&q, out, sizeof(out));
        TEST_CHECK(got == sizeof(pad) || got == rem_len);
    }
    TEST_CHECK(queue_get(&q, out, sizeof(out)) == 2048);
    TEST_CHECK(out[0] == 0x77);
    pthread_join(tp, NULL);
    queue_destroy(&q);
}

static void test_readable_baton_handoff(void) {
    queue_t q;
    queue_init(&q, (size_t) getpagesize());

    baton_cons_arg_t c1 = { &q, 1, 0 };
    baton_cons_arg_t c2 = { &q, 9, 0 };
    pthread_t t1, t2;

    pthread_create(&t1, NULL, baton_consumer, &c1);
    pthread_create(&t2, NULL, baton_consumer, &c2);

    // Wait until both consumers are blocked on readable
    for(;;) {
        pthread_mutex_lock(&q.lock);
        unsigned int w = q.readable_waiters;
        pthread_mutex_unlock(&q.lock);
        if(w == 2) break;
        usleep(100);
    }

    // Enqueue 10 messages; c1 takes 1 and exits, c2 must still wake and drain the remaining 9
    for(size_t i = 0; i < 10; i++) {
        queue_put(&q, (uint8_t *) &i, sizeof(i));
    }

    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    TEST_CHECK(c1.got == 1 && c2.got == 9);

    // Second empty->wait->put cycle on the same queue verifies readable_pending was cleared
    baton_cons_arg_t c3 = { &q, 1, 0 };
    pthread_t t3;
    pthread_create(&t3, NULL, baton_consumer, &c3);
    for(;;) {
        pthread_mutex_lock(&q.lock);
        unsigned int w = q.readable_waiters;
        pthread_mutex_unlock(&q.lock);
        if(w == 1) break;
        usleep(100);
    }
    size_t v = 42;
    queue_put(&q, (uint8_t *) &v, sizeof(v));
    pthread_join(t3, NULL);
    TEST_CHECK(c3.got == 1);

    queue_destroy(&q);
}

static void test_multiproducer_writeable(void) {
    const size_t page = (size_t) getpagesize();
    queue_t q;
    queue_init(&q, page);

    // Fill the queue completely with 64-byte chunks plus one tail filler so 0 bytes remain
    uint8_t fill[64];
    memset(fill, 0x11, sizeof(fill));
    size_t filled = 0;
    size_t used = 0;
    while(page - used >= 64 + sizeof(size_t)) {
        queue_put(&q, fill, sizeof(fill));
        used += 64 + sizeof(size_t);
        filled++;
    }
    size_t tail_len = 0;
    if(page - used >= sizeof(size_t)) {
        tail_len = page - used - sizeof(size_t);
        queue_put(&q, fill, tail_len);
        filled++;
    }

    // Launch a large producer (2048 B) and a small producer (8 B); both block on writeable
    write_prod_arg_t p_large = { &q, 2048, 0xaa };
    write_prod_arg_t p_small = { &q, 8, 0xbb };
    pthread_t tl, ts;
    pthread_create(&tl, NULL, write_producer, &p_large);
    pthread_create(&ts, NULL, write_producer, &p_small);

    for(;;) {
        pthread_mutex_lock(&q.lock);
        unsigned int w = q.writeable_waiters;
        pthread_mutex_unlock(&q.lock);
        if(w == 2) break;
        usleep(100);
    }

    // Pop two 64-byte messages: enough for p_small (16 B), not enough for p_large (2056 B)
    uint8_t out[2048];
    TEST_CHECK(queue_get(&q, out, sizeof(out)) == 64);
    TEST_CHECK(queue_get(&q, out, sizeof(out)) == 64);
    filled -= 2;

    // p_small must be able to finish even while p_large still waits
    pthread_join(ts, NULL);

    // Drain remaining messages so p_large finishes
    size_t seen_small = 0, seen_large = 0;
    for(size_t i = 0; i < filled + 2; i++) {
        size_t got = queue_get(&q, out, sizeof(out));
        if(got == 8 && out[0] == 0xbb) seen_small++;
        else if(got == 2048 && out[0] == 0xaa) seen_large++;
        else TEST_CHECK((got == 64 || got == tail_len) && (got == 0 || out[0] == 0x11));
    }
    pthread_join(tl, NULL);
    TEST_CHECK(seen_small == 1 && seen_large == 1);

    queue_destroy(&q);
}

int main(int argc, char *argv[]){
    (void) argc;
    (void) argv;

    queue_t q;
    queue_init(&q, BUFFER_SIZE);

    pthread_t publisher;
    pthread_t consumers[NUM_THREADS];
    consumer_result_t results[NUM_THREADS];

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    
    pthread_create(&publisher, &attr, &publisher_loop, (void *) &q);
    
    intptr_t i;
    for(i = 0; i < NUM_THREADS; i++){
        results[i].q = &q;
        results[i].count = 0;
        results[i].sum = 0;
        results[i].xorsum = 0;
        pthread_create(&consumers[i], &attr, &consumer_loop, (void *) &results[i]);
    }
    
    intptr_t sent;
    pthread_join(publisher, (void **) &sent);
    printf("publisher sent %ld messages\n", sent);
    
    intptr_t recd[NUM_THREADS];
    size_t total_sum = 0;
    size_t total_xor = 0;
    for(i = 0; i < NUM_THREADS; i++){
        pthread_join(consumers[i], (void **) &recd[i]);
        printf("consumer %ld received %ld messages\n", i, recd[i]);
        total_sum += results[i].sum;
        total_xor ^= results[i].xorsum;
    }

    size_t total_msgs = (size_t) NUM_THREADS * (size_t) MESSAGES_PER_THREAD;
    size_t exp_sum = (total_msgs * (total_msgs - 1)) / 2;
    size_t exp_xor = 0;
    switch((total_msgs - 1) & 3) {
        case 0: exp_xor = total_msgs - 1; break;
        case 1: exp_xor = 1; break;
        case 2: exp_xor = total_msgs; break;
        case 3: exp_xor = 0; break;
    }
    TEST_CHECK((size_t) sent == total_msgs);
    TEST_CHECK(total_sum == exp_sum);
    TEST_CHECK(total_xor == exp_xor);
    
    pthread_attr_destroy(&attr);
    
    queue_destroy(&q);

    test_variable_wraparound();
    test_oversized_waiters();
    test_readable_baton_handoff();
    test_multiproducer_writeable();
    
    return 0;
}
