/* recvx.log on Switch, written by a thread of its own. A write to the SD card took about 24 ms on a
   Switch 2, most of a game frame, for every line; and two threads writing to the file at once
   overwrote each other's text. stdout and stderr go to a device "log:" that keeps the text in
   memory, and only the thread waits for the card. */
#include <sys/iosupport.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define RING 0x40000u
static char ring[RING];
static unsigned head, tail;   /* bytes put and written since the start */
static unsigned lost;         /* bytes that found no room */
static int file = -1, running, stopping;
static pthread_t writer;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t more = PTHREAD_COND_INITIALIZER;

static void put_file(const char* p, size_t n)
{
    while (n) {
        ssize_t k = write(file, p, n);
        if (k <= 0) return;   /* card full or gone: the game goes on without a log */
        p += k; n -= (size_t)k;
    }
}

static int log_open(struct _reent* r, void* fd, const char* path, int flags, int mode) { (void)r; (void)fd; (void)path; (void)flags; (void)mode; return 0; }
static int log_close(struct _reent* r, void* fd) { (void)r; (void)fd; return 0; }

static ssize_t log_write(struct _reent* r, void* fd, const char* p, size_t len)
{
    (void)r; (void)fd;
    pthread_mutex_lock(&lock);
    if (!running) put_file(p, len);
    else if (len > RING - (head - tail)) lost += (unsigned)len;   /* never waits */
    else {
        unsigned at = head % RING, n = RING - at < len ? RING - at : (unsigned)len;
        memcpy(ring + at, p, n);
        memcpy(ring, p + n, len - n);
        head += (unsigned)len;
        pthread_cond_signal(&more);
    }
    pthread_mutex_unlock(&lock);
    return (ssize_t)len;
}

static void* write_out(void* ud)
{
    (void)ud;
    pthread_mutex_lock(&lock);
    for (;;) {
        unsigned at = tail % RING, n = head - tail, gone = lost;
        if (!n && !gone) {
            if (stopping) break;
            pthread_cond_wait(&more, &lock);
            continue;
        }
        if (n > RING - at) n = RING - at;
        if (n) gone = 0;   /* told once the text before it is written */
        else lost = 0;
        pthread_mutex_unlock(&lock);
        put_file(ring + at, n);
        if (gone) {
            char b[64];
            put_file(b, (size_t)snprintf(b, sizeof(b), "\nlog: %u bytes lost here\n", gone));
        }
        pthread_mutex_lock(&lock);
        tail += n;
    }
    running = 0;   /* from here log_write writes itself */
    pthread_mutex_unlock(&lock);
    return NULL;
}

/* all text so far is in the file, and the thread has ended (hbmenu needs that); later text is
   written at once */
void sdl3c_log_stop(void)
{
    int join;
    pthread_mutex_lock(&lock);
    join = running && !stopping;
    stopping = 1;
    pthread_cond_signal(&more);
    pthread_mutex_unlock(&lock);
    if (join) pthread_join(writer, NULL);
}

/* 0, or -1: no log file */
int sdl3c_log_start(const char* path)
{
    static const devoptab_t dev = { .name = "log", .open_r = log_open, .close_r = log_close, .write_r = log_write };
    file = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (file < 0 || AddDevice(&dev) < 0) return -1;
    running = pthread_create(&writer, NULL, write_out, NULL) == 0;   /* else log_write writes itself */
    return 0;
}
