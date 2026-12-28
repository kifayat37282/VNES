/* Stand-in for libpulse-simple so the PulseAudio path can be tested without a server.
 * Records the connection parameters and the PCM it receives, paced in real time. */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
typedef struct { int format; unsigned rate; unsigned char channels; } ss_t;
typedef struct { unsigned a, b, c, d, e; } at_t;
static FILE *out; static unsigned rate;
void *pa_simple_new(const char *server, const char *name, int dir, const char *dev, const char *sn,
                    const ss_t *ss, const void *map, const at_t *at, int *err)
{
    (void)dev; (void)sn; (void)map;
    if (getenv("VNES_FAKE_PA_FAIL")) { if (err) *err = 6; return 0; }
    FILE *f = fopen(getenv("VNES_FAKE_PA_LOG"), "w");
    fprintf(f, "server=%s name=%s dir=%d format=%d rate=%u channels=%u tlength=%u\n", server ? server : "(null)",
            name, dir, ss->format, ss->rate, ss->channels, at ? at->b : 0);
    fclose(f);
    out = fopen(getenv("VNES_FAKE_PA_PCM"), "wb");
    rate = ss->rate;
    return (void *)1;
}
int pa_simple_write(void *s, const void *d, size_t n, int *err)
{
    (void)s; (void)err;
    fwrite(d, 1, n, out); fflush(out);
    usleep((useconds_t)(1000000.0 * (double)(n / 2) / rate));
    return 0;
}
void pa_simple_free(void *s) { (void)s; if (out) fclose(out); }
const char *pa_strerror(int e) { (void)e; return "Connection refused (fake)"; }
