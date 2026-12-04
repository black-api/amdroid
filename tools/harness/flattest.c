/* flattest.c — runs apps/mp4flat.c on the host: an ordinary MP4 in, fragmented MP4 out.
 *
 *   flattest IN.mp4 OUT.mp4 [seek_seconds]
 *
 * OUT is the init segment followed by every fragment, which ffmpeg and mediatest can read.
 * Exit 0 done, 3 not an ordinary MP4, 4 cannot be played (the reason is printed).
 * Build: gcc -ffreestanding -Iinclude -c apps/mp4flat.c -o out/mtest/mp4flat.o &&
 *        gcc -g -o out/mtest/flattest tools/harness/flattest.c out/mtest/mp4flat.o */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

typedef int (*read_fn)(void *, uint32_t, void *, uint32_t);
void *mp4flat_open(read_fn, void *, uint32_t, const char **);
void  mp4flat_close(void *);
const unsigned char *mp4flat_init(const void *, uint32_t *);
int   mp4flat_next(void *, unsigned char **, uint32_t *);
void  mp4flat_seek(void *, int64_t);

void *kmalloc(size_t n){ return malloc(n); }
void  kfree(void *p){ free(p); }

static int rd(void *ctx, uint32_t off, void *buf, uint32_t len){
    return fseek(ctx, off, SEEK_SET) == 0 && fread(buf, 1, len, ctx) == len ? 0 : -1;
}

int main(int argc, char **argv){
    if(argc < 3){ fprintf(stderr, "usage: flattest IN OUT [seek_s]\n"); return 2; }
    FILE *in = fopen(argv[1], "rb");
    if(!in){ perror(argv[1]); return 1; }
    fseek(in, 0, SEEK_END);
    uint32_t size = (uint32_t)ftell(in);
    const char *err = NULL;
    void *m = mp4flat_open(rd, in, size, &err);
    if(!m){ if(err){ printf("error: %s\n", err); return 4; } printf("not an ordinary MP4\n"); return 3; }
    FILE *out = fopen(argv[2], "wb");
    uint32_t len;
    const unsigned char *init = mp4flat_init(m, &len);
    fwrite(init, 1, len, out);
    if(argc > 3) mp4flat_seek(m, (int64_t)(atof(argv[3]) * 1e6));
    unsigned char *f;
    int r, n = 0;
    uint32_t big = 0;
    while((r = mp4flat_next(m, &f, &len)) == 1){ fwrite(f, 1, len, out); if(len > big) big = len; free(f); n++; }
    printf("%d fragments, init %s, largest %u bytes, end %d\n", n, "written", big, r);
    fclose(out); fclose(in);
    mp4flat_close(m);
    return r < 0 ? 1 : 0;
}
