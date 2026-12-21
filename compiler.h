#ifndef CLOX_IMPL_COMPILER_H
#define CLOX_IMPL_COMPILER_H

#include "object.h"
#include "vm.h"

ObjFunction* compile(const char* source);
void markCompilerRoots();

#endif //CLOX_IMPL_COMPILER_H
