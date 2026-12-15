#ifndef TV_DEBUG_H
#define TV_DEBUG_H


#ifdef TV_DEBUG_TRACE
#define TV_DBG(fmt, ...) fprintf(stderr, fmt, ##__VA_ARGS__)
#define TV_DBG_HOT(fmt, ...) fprintf(stderr, fmt, ##__VA_ARGS__)
#else
#define TV_DBG(fmt, ...) ((void)0)
#define TV_DBG_HOT(fmt, ...) ((void)0)
#endif

#endif
