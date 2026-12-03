/* qjs shim: <stdio.h> — only the formatted-output surface quickjs-ng needs. snprintf and
 * vsnprintf are real (qjs_shim.c); the FILE stream calls are debug paths (compiled out
 * under NDEBUG) and are routed to the serial console or stubbed. */
#ifndef QJS_SHIM_STDIO_H
#define QJS_SHIM_STDIO_H
#include <stddef.h>
#include <stdarg.h>

typedef struct _QJS_FILE FILE;
extern FILE *qjs_stdout, *qjs_stderr, *qjs_stdin;
#define stdout qjs_stdout
#define stderr qjs_stderr
#define stdin  qjs_stdin
#ifndef EOF
#define EOF (-1)
#endif

int snprintf(char *buf, size_t n, const char *fmt, ...) __attribute__((format(printf,3,4)));
int vsnprintf(char *buf, size_t n, const char *fmt, va_list ap);
int sprintf(char *buf, const char *fmt, ...) __attribute__((format(printf,2,3)));
int printf(const char *fmt, ...) __attribute__((format(printf,1,2)));
int fprintf(FILE *f, const char *fmt, ...) __attribute__((format(printf,2,3)));
int vfprintf(FILE *f, const char *fmt, va_list ap);
int fputc(int c, FILE *f);
int fputs(const char *s, FILE *f);
int putchar(int c);
int puts(const char *s);
size_t fwrite(const void *p, size_t sz, size_t n, FILE *f);
int fflush(FILE *f);
#endif
