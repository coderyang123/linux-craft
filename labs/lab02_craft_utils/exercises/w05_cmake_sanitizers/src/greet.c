#include "greet.h"

#include <stdio.h>

void greet_print(const char* name)
{
    printf("Hello from Modern CMake Target, %s!\n", (name != nullptr) ? name : "world");
}
