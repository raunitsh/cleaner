// Small foundation used everywhere: integer names, array, sort, strings.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int16_t  i16;
typedef int32_t  i32;
typedef int64_t  i64;

template <class T>
static inline T
min (T a, T b)
{
    return b < a ? b : a;
}
template <class T>
static inline T
max (T a, T b)
{
    return a < b ? b : a;
}
template <class T>
static inline T
clamp (T v, T lo, T hi)
{
    return v < lo ? lo : hi < v ? hi :
                                  v;
}
template <class T>
static inline void
swap (T & a, T & b)
{
    T t = a;
    a   = b;
    b   = t;
}

// One past the last element, to walk an array with a pointer.
template <class T, size_t N>
static inline T *
array_end (T (&a)[N])
{
    return a + N;
}

[[noreturn]] static inline void
die (const char * msg)
{
    fprintf (stderr, "cleaner: %s\n", msg);
    abort ();
}

// Growable array of plain data. No destructor: call release().
template <class T>
struct Vec {
    T *    d;
    size_t n, cap;

    void
    reserve (size_t want)
    {
        T *    p;
        size_t c = cap ? cap * 2 : 16;

        if (want <= cap)
            return;
        if (c < want)
            c = want;
        p = (T *) realloc ((void *) d, c * sizeof (T));
        if (!p)
            die ("out of memory");
        d   = p;
        cap = c;
    }
    T *
    push (const T & v)
    {
        T copy = v;        // v may live inside d
        reserve (n + 1);
        d[n] = copy;
        return &d[n++];
    }
    void
    append (const T * src, size_t count)
    {
        if (!count)
            return;
        reserve (n + count);
        memcpy ((void *) (d + n), (const void *) src, count * sizeof (T));
        n += count;
    }
    void
    clear ()
    {
        n = 0;
    }
    void
    release ()
    {
        free ((void *) d);
        d = nullptr;
        n = cap = 0;
    }
    T &
    operator[] (size_t i)
    {
        return d[i];
    }
    const T &
    operator[] (size_t i) const
    {
        return d[i];
    }
};

template <class T, class Less>
static void
sift_down (T * a, size_t i, size_t n, Less less)
{
    size_t c;

    for (;;) {
        c = i * 2 + 1;
        if (c >= n)
            return;
        if (c + 1 < n && less (a[c], a[c + 1]))
            c++;
        if (!less (a[i], a[c]))
            return;
        swap (a[i], a[c]);
        i = c;
    }
}

// Quicksort, falling back to heapsort when a range partitions badly.
template <class T, class Less>
static void
sort_range (T * a, size_t n, Less less, int depth)
{
    size_t i, e, m, j, left;
    T      pivot, v;

    while (n > 16) {
        if (depth-- == 0) {
            for (i = n / 2; i-- > 0;)
                sift_down (a, i, n, less);
            for (e = n - 1; e > 0; e--) {
                swap (a[0], a[e]);
                sift_down (a, 0, e, less);
            }
            return;
        }
        m = n / 2;
        if (less (a[m], a[0]))
            swap (a[m], a[0]);
        if (less (a[n - 1], a[0]))
            swap (a[n - 1], a[0]);
        if (less (a[n - 1], a[m]))
            swap (a[n - 1], a[m]);
        pivot = a[m];
        i     = 0;
        j     = n - 1;
        for (;;) {
            while (less (a[i], pivot))
                i++;
            while (less (pivot, a[j]))
                j--;
            if (i >= j)
                break;
            swap (a[i], a[j]);
            i++;
            j--;
        }
        left = j + 1;
        if (left < n - left) {
            sort_range (a, left, less, depth);
            a += left;
            n -= left;
        } else {
            sort_range (a + left, n - left, less, depth);
            n = left;
        }
    }
    for (i = 1; i < n; i++) {
        v = a[i];
        j = i;
        for (; j > 0 && less (v, a[j - 1]); j--)
            a[j] = a[j - 1];
        a[j] = v;
    }
}
template <class T, class Less>
static void
sort (T * a, size_t n, Less less)
{
    int    depth = 2;
    size_t k;

    for (k = n; k; k >>= 1)
        depth += 2;
    sort_range (a, n, less, depth);
}

static inline char
lower (char c)
{
    return c >= 'A' && c <= 'Z' ? (char) (c + 32) : c;
}

// "1.4 GiB"; buf needs 16 bytes.
const char * fmt_size (u64 bytes, char * buf);
// "1,234,567"; buf needs 32 bytes.
const char * fmt_count (u64 v, char * buf);
