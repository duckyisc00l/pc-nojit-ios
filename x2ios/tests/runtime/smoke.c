#include <stdio.h>
#include <string.h>
#include "x2/x2.h"

int main(void) {
    const char *v = x2_runtime_version();
    printf("x2 runtime %s\n", v);
    return strcmp(v, "0.0") != 0;
}
