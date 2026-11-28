/* _FORTIFY_SOURCE requires optimization and must precede system headers. */
#undef _FORTIFY_SOURCE
#if defined(__OPTIMIZE__) && __OPTIMIZE__ > 0
#define _FORTIFY_SOURCE 2
#endif
