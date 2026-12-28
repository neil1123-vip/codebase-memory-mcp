#ifndef CBM_PIPELINE_CANCELLABLE_SORT_H
#define CBM_PIPELINE_CANCELLABLE_SORT_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

typedef struct {
    unsigned char *items;
    size_t width;
    int (*compare)(const void *, const void *);
    bool (*cancelled)(void *);
    void *context;
    void *scratch;
} cbm_cancellable_sort_t;

static inline void cbm_cancellable_sort_swap(const cbm_cancellable_sort_t *sort, size_t left,
                                             size_t right) {
    unsigned char *a = sort->items + left * sort->width;
    unsigned char *b = sort->items + right * sort->width;
    memcpy(sort->scratch, a, sort->width);
    memcpy(a, b, sort->width);
    memcpy(b, sort->scratch, sort->width);
}

static inline bool cbm_cancellable_sort_sift(const cbm_cancellable_sort_t *sort, size_t root,
                                             size_t count) {
    while (root < count / 2) {
        if (sort->cancelled(sort->context)) {
            return false;
        }
        size_t child = root * 2 + 1;
        unsigned char *larger = sort->items + child * sort->width;
        if (child + 1 < count && sort->compare(larger, larger + sort->width) < 0) {
            child++;
            larger += sort->width;
        }
        if (sort->compare(sort->items + root * sort->width, larger) >= 0) {
            break;
        }
        cbm_cancellable_sort_swap(sort, root, child);
        root = child;
    }
    return true;
}

/* Scratch must hold one element and be separate from the array. */
static inline bool cbm_cancellable_sort(void *items, size_t count, size_t width,
                                        int (*compare)(const void *, const void *),
                                        bool (*cancelled)(void *), void *context, void *scratch) {
    const cbm_cancellable_sort_t sort = {items, width, compare, cancelled, context, scratch};
    for (size_t i = count / 2; i > 0; i--) {
        if (!cbm_cancellable_sort_sift(&sort, i - 1, count)) {
            return false;
        }
    }
    for (size_t end = count; end > 1; end--) {
        if (cancelled(context)) {
            return false;
        }
        cbm_cancellable_sort_swap(&sort, 0, end - 1);
        if (!cbm_cancellable_sort_sift(&sort, 0, end - 1)) {
            return false;
        }
    }
    return !cancelled(context);
}

#endif /* CBM_PIPELINE_CANCELLABLE_SORT_H */
