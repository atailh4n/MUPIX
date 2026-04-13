#include <stdlib.h>
#include <string.h>

// Forward declarations of kernel functions
extern void *kmalloc(size_t size);
extern void kfree(void *ptr);

void itoa(int n, char* s) {
    int i, sign;

    if ((sign = n) < 0)
        n = -n;
    i = 0;
    do {
        s[i++] = n % 10 + '0';
    } while ((n /= 10) > 0);
    if (sign < 0)
        s[i++] = '-';
    s[i] = '\0';

    // Reverse the string
    int j, k;
    char temp;
    for (j = 0, k = strlen(s) - 1; j < k; j++, k--) {
        temp = s[j];
        s[j] = s[k];
        s[k] = temp;
    }
}

void *malloc(size_t size) {
    return kmalloc(size);
}

void free(void *ptr) {
    kfree(ptr);
}
