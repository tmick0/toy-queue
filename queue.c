#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <stdarg.h>
#include <fcntl.h>
#include <errno.h>

#include <linux/memfd.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <sys/types.h>

#include "queue_internal.h"

/** Convenience wrapper around memfd_create syscall, because apparently this is
  * so scary that glibc doesn't provide it...
  */
#if __GLIBC__ < 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ < 27)
static inline int memfd_create(const char *name, unsigned int flags) {
    return syscall(__NR_memfd_create, name, flags);
}
#endif

/** Convenience wrappers for erroring out
  */
static inline void queue_error(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    fprintf(stderr, "queue error: ");
    vfprintf(stderr, fmt, args);
    fprintf(stderr, "\n");
    va_end(args);
    abort();
}
static inline void queue_error_errno(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    fprintf(stderr, "queue error: ");
    vfprintf(stderr, fmt, args);
    fprintf(stderr, " (errno %d)\n", errno);
    va_end(args);
    abort();
}

void queue_init(queue_t *q, size_t s) {

    /* We're going to use a trick where we mmap two adjacent pages (in virtual memory) that point to the
     * same physical memory. This lets us optimize memory access, by virtue of the fact that we don't need
     * to even worry about wrapping our pointers around until we go through the entire buffer. Too bad this
     * isn't portable, because it's so fun.
     */ 

    // Check that the requested size is a multiple of a page. If it isn't, we're in trouble.
    if(s % getpagesize() != 0) {
        queue_error("Requested size (%lu) is not a multiple of the page size (%d)", s, getpagesize());
    }
    
    // Create an anonymous file backed by memory
    if((q->fd = memfd_create("queue_region", 0)) == -1){
        queue_error_errno("Could not obtain anonymous file");
    }
    
    // Set buffer size
    if(ftruncate(q->fd, s) != 0){
        queue_error_errno("Could not set size of anonymous file");
    }
    
    // Ask mmap for a good address
    if((q->buffer = mmap(NULL, 2 * s, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)) == MAP_FAILED){
        queue_error_errno("Could not allocate virtual memory");
    }
    
    // Mmap first region
    if(mmap(q->buffer, s, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, q->fd, 0) == MAP_FAILED){
        queue_error_errno("Could not map buffer into virtual memory");
    }
    
    // Mmap second region, with exact address
    if(mmap(q->buffer + s, s, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, q->fd, 0) == MAP_FAILED){
        queue_error_errno("Could not map buffer into virtual memory");
    }
    
    // Initialize synchronization primitives
    if(pthread_mutex_init(&q->lock, NULL) != 0){
        queue_error_errno("Could not initialize mutex");
    }
    if(pthread_cond_init(&q->readable, NULL) != 0){
        queue_error_errno("Could not initialize condition variable");
    }
    if(pthread_cond_init(&q->writeable, NULL) != 0){
        queue_error_errno("Could not initialize condition variable");
    }
    
    // Initialize remaining members
    q->size = s;
    q->head = 0;
    q->tail = 0;
    q->head_seq = 0;
    q->readable_waiters = 0;
    q->writeable_waiters = 0;
    q->writeable_signaled = 0;
    q->oversized_waiters = 0;
    q->readable_pending = 0;
}

void queue_destroy(queue_t *q) {
    if(munmap(q->buffer + q->size, q->size) != 0){
        queue_error_errno("Could not unmap buffer");
    }
    
    if(munmap(q->buffer, q->size) != 0){
        queue_error_errno("Could not unmap buffer");
    }
    
    if(close(q->fd) != 0){
        queue_error_errno("Could not close anonymous file");
    }

    if(pthread_mutex_destroy(&q->lock) != 0){
        queue_error_errno("Could not destroy mutex");
    }
    
    if(pthread_cond_destroy(&q->readable) != 0){
        queue_error_errno("Could not destroy condition variable");
    }
    
    if(pthread_cond_destroy(&q->writeable) != 0){
        queue_error_errno("Could not destroy condition variable");
    }
}

void queue_put(queue_t *q, uint8_t *buffer, size_t size) {
    pthread_mutex_lock(&q->lock);
    
    // Wait for space to become available
    while(q->size - (q->tail - q->head) < size + sizeof(message_t)) {
        q->writeable_waiters++;
        pthread_cond_wait(&q->writeable, &q->lock);
        q->writeable_waiters--;
        if(q->writeable_signaled > 0) {
            q->writeable_signaled--;
        }
    }
    
    // Construct header
    message_t m;
    m.len = size;
    
    // Write message
    memcpy(&q->buffer[q->tail                    ], &m,     sizeof(message_t));
    memcpy(&q->buffer[q->tail + sizeof(message_t)], buffer, size             );
    
    // Increment write index
    q->tail  += size + sizeof(message_t);
    
    // Wake at most one waiting consumer while a wakeup is not already in flight
    if(q->readable_waiters > 0 && !q->readable_pending) {
        q->readable_pending = 1;
        pthread_cond_signal(&q->readable);
    }
    pthread_mutex_unlock(&q->lock);
}

size_t queue_get(queue_t *q, uint8_t *buffer, size_t max) {
    pthread_mutex_lock(&q->lock);
    
    // Wait for a message that we can successfully consume to reach the front of the queue
    message_t m;
    for(;;) {
    
        // Wait for a message to arrive
        while((q->tail - q->head) == 0){
            q->readable_waiters++;
            pthread_cond_wait(&q->readable, &q->lock);
            q->readable_waiters--;
            q->readable_pending = 0;
        }
        
        // Read message header
        memcpy(&m, &q->buffer[q->head], sizeof(message_t));
        
        // Message too long, wait for someone else to consume it
        if(m.len > max){
            const size_t seq = q->head_seq;
            if(q->readable_waiters > 0 && !q->readable_pending) {
                q->readable_pending = 1;
                pthread_cond_signal(&q->readable);
            }
            while(q->head_seq == seq) {
                q->writeable_waiters++;
                q->oversized_waiters++;
                pthread_cond_wait(&q->writeable, &q->lock);
                q->oversized_waiters--;
                q->writeable_waiters--;
                if(q->writeable_signaled > 0) {
                    q->writeable_signaled--;
                }
            }
            continue;
        }
        
        // We successfully consumed the header of a suitable message, so proceed
        break;
    } 
    
    // Read message body
    memcpy(buffer, &q->buffer[q->head + sizeof(message_t)], m.len);
    
    // Consume the message by incrementing the read pointer
    q->head += m.len + sizeof(message_t);
    q->head_seq++;
    
    // When read buffer moves into 2nd memory region, we can reset to the 1st region
    if(q->head >= q->size) {
        q->head -= q->size;
        q->tail -= q->size;
    }
    
    // Pass the readable baton if messages remain for other sleeping consumers
    if(q->readable_waiters > 0 && !q->readable_pending && q->head != q->tail) {
        q->readable_pending = 1;
        pthread_cond_signal(&q->readable);
    }
    
    // Wake waiters on writeable only when needed
    if(q->writeable_waiters > 0) {
        if(q->oversized_waiters > 0) {
            q->writeable_signaled = q->writeable_waiters;
            pthread_cond_broadcast(&q->writeable);
        } else if(q->writeable_waiters > q->writeable_signaled) {
            q->writeable_signaled++;
            pthread_cond_signal(&q->writeable);
        }
    }
    pthread_mutex_unlock(&q->lock);
    
    return m.len;
}
