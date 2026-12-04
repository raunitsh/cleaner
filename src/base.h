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
Min (T a, T b)
{
    return b < a ? b : a;
}
template <class T>
static inline T
Max (T a, T b)
{
    return a < b ? b : a;
}
template <class T>
static inline T
Clamp (T v, T lo, T hi)
{
    return v < lo ? lo : hi < v ? hi :
                                  v;
}
template <class T>
static inline void
Swap (T & a, T & b)
{
    T t = a;
    a   = b;
    b   = t;
}

// One past the last element, to walk an array with a pointer.
template <class T, size_t N>
static inline T *
ArrayEnd (T (&a)[N])
{
    return a + N;
}

[[noreturn]] static inline void
Die (const char * msg)
{
    fprintf (stderr, "cleaner: %s\n", msg);
    abort ();
}

// Growable array of plain data. No destructor: call Release().
template <class T>
struct Vec {
    T *    d;
    size_t n, cap;

    void
    Reserve (size_t want)
    {
        T *    p;
        size_t c = cap ? cap * 2 : 16;

        if (want <= cap)
            return;
        if (c < want)
            c = want;
        p = (T *) realloc ((void *) d, c * sizeof (T));
        if (!p)
            Die ("out of memory");
        d   = p;
        cap = c;
    }
    T *
    Push (const T & v)
    {
        T copy = v;        // v may live inside d
        Reserve (n + 1);
        d[n] = copy;
        return &d[n++];
    }
    void
    Append (const T * src, size_t count)
    {
        if (!count)
            return;
        Reserve (n + count);
        memcpy ((void *) (d + n), (const void *) src, count * sizeof (T));
        n += count;
    }
    void
    Clear ()
    {
        n = 0;
    }
    void
    Release ()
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

template <class T, class Order>
static void
SiftDown (T * a, size_t i, size_t n, const Order & order)
{
    size_t c;

    for (;;) {
        c = i * 2 + 1;
        if (c >= n)
            return;
        if (c + 1 < n && order.Less (a[c], a[c + 1]))
            c++;
        if (!order.Less (a[i], a[c]))
            return;
        Swap (a[i], a[c]);
        i = c;
    }
}

// Quicksort, falling back to heapsort when a range partitions badly.
template <class T, class Order>
static void
SortRange (T * a, size_t n, const Order & order, int depth)
{
    size_t i, e, m, j, left;
    T      pivot, v;

    while (n > 16) {
        if (depth-- == 0) {
            for (i = n / 2; i-- > 0;)
                SiftDown (a, i, n, order);
            for (e = n - 1; e > 0; e--) {
                Swap (a[0], a[e]);
                SiftDown (a, 0, e, order);
            }
            return;
        }
        m = n / 2;
        if (order.Less (a[m], a[0]))
            Swap (a[m], a[0]);
        if (order.Less (a[n - 1], a[0]))
            Swap (a[n - 1], a[0]);
        if (order.Less (a[n - 1], a[m]))
            Swap (a[n - 1], a[m]);
        pivot = a[m];
        i     = 0;
        j     = n - 1;
        for (;;) {
            while (order.Less (a[i], pivot))
                i++;
            while (order.Less (pivot, a[j]))
                j--;
            if (i >= j)
                break;
            Swap (a[i], a[j]);
            i++;
            j--;
        }
        left = j + 1;
        if (left < n - left) {
            SortRange (a, left, order, depth);
            a += left;
            n -= left;
        } else {
            SortRange (a + left, n - left, order, depth);
            n = left;
        }
    }
    for (i = 1; i < n; i++) {
        v = a[i];
        j = i;
        for (; j > 0 && order.Less (v, a[j - 1]); j--)
            a[j] = a[j - 1];
        a[j] = v;
    }
}
template <class T, class Order>
static void
Sort (T * a, size_t n, const Order & order)
{
    int    depth = 2;
    size_t k;

    for (k = n; k; k >>= 1)
        depth += 2;
    SortRange (a, n, order, depth);
}

static inline char
Lower (char c)
{
    return c >= 'A' && c <= 'Z' ? (char) (c + 32) : c;
}

// "1.4 GiB"; buf needs 16 bytes.
const char * FmtSize (u64 bytes, char * buf);
// "1,234,567"; buf needs 32 bytes.
const char * FmtCount (u64 v, char * buf);
