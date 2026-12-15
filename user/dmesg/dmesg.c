#include <stdio.h>
#include <unistd.h>
#include <string.h>

int main(void)
{
    char buf[4096];
    int n = dmesg(buf, sizeof(buf));
    if (n < 0)
    {
        printf("dmesg: failed (%d)\n", n);
        return 1;
    }
    printf("%s\n", buf);
    return 0;
}
