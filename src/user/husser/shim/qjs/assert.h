/* qjs shim: <assert.h> — NDEBUG is always set for the QuickJS objects, so assert is a
 * no-op; the non-NDEBUG form is kept for completeness. */
#ifndef QJS_SHIM_ASSERT_H
#define QJS_SHIM_ASSERT_H
#undef assert
#ifdef NDEBUG
#define assert(e) ((void)0)
#else
void qjs_assert_fail(const char *expr, const char *file, int line);
#define assert(e) ((e) ? (void)0 : qjs_assert_fail(#e, __FILE__, __LINE__))
#endif
#ifndef static_assert
#define static_assert _Static_assert
#endif
#endif
