#include <stdlib.h>
#include "vm.h"

#ifdef DEBUG_LOG_GC
#include <stdio.h>
#include "debug.h"
#endif

#include "compiler.h"
#include "memory.h"

void* reallocate(void* pointer, size_t oldSize, size_t newSize) {

  // perform garbage collection right before allocating memory
  if (newSize > oldSize) {
#ifdef DEBUG_STRESS_GC
    collectGarbage();
#endif
  }

  if (newSize == 0) {
    free(pointer);
    return NULL;
  }

  void* result = realloc(pointer, newSize);
  if (result == NULL) exit(1);
  return result;
}

// mark an object as visited
void markObject(Obj* object) {
  // NULL check is needed here because the object being pointed to could be optional
  if (object == NULL) return;

#ifdef DEBUG_LOG_GC
  printf("%p mark ", (void*)object);
  printValue(OBJ_VAL(object));
  printf("\n");
#endif

  object->isMarked = true;
}

// ensure the value is actually on the heap
void markValue(Value value) {
  if (IS_OBJ(value)) markObject(AS_OBJ(value));
}

// return borrowed bits back to the OS
static void freeObject(Obj* object) {
#ifdef DEBUG_LOG_GC
  printf("%p free type %d\n", (void*)object, object->type);
#endif

  switch (object->type) {
    case OBJ_CLOSURE: {
      // ObjClosure does not own the ObjUpvalue objects themselves, but does own the array that has the
      //    pointers to those upvalues
      ObjClosure* closure = (ObjClosure*)object;
      FREE_ARRAY(ObjUpvalue*, closure->upvalues, closure->upvalueCount);
      // only free the ObjClosure itself and not the ObjFunction - the closure doesn't own the function
      // there can be multiple closures that reference the same function - ObjFunction can't be freed until all
      //    objects that reference it are gone, even the surrounding function whose constant table contains it
      FREE(ObjClosure, object);
      break;
    }
    case OBJ_FUNCTION: {
      // don’t need to explicitly free the function’s name because it’s an ObjString
      // that means we can let the garbage collector manage its lifetime - once it's made
      ObjFunction* function = (ObjFunction*)object;
      freeChunk(&function->chunk);
      FREE(ObjFunction, object);
      break;
    }
    case OBJ_NATIVE:
      FREE(ObjNative, object);
      break;
    case OBJ_STRING: {
      ObjString* string = (ObjString*)object;
      FREE_ARRAY(char, string->chars, string->length + 1);
      FREE(ObjString, object);
      break;
    }
    case OBJ_UPVALUE:
      // multiple closures can close over the same variable, so ObjUpvalue does not own the variable it references
      // therefore, the only thing that needs to be freed is the object ObjUpvalue itself
      FREE(ObjUpvalue, object);
      break;
  }
}

static void markRoots() {
  // most roots/temporaries are on the stack, so start by walking that. for each, mark it
  for (Value* slot = vm.stack; slot < vm.stackTop; slot++) {
    markValue(*slot);
  }

  // the vm maintains a separate stack of call frames, each of which contains a pointer to the closure being called
  // since the vm uses those pointers to access constants and upvalues, then closure need to be kept around
  for (int i = 0; i < vm.frameCount; i++) {
    markObject((Obj*)vm.frames[i].closure);
  }

  // the open upvalue list is another set of value s the vm has access to
  for (ObjUpvalue* upvalue = vm.openUpvalues; upvalue != NULL; upvalue = upvalue->next) {
    markObject((Obj*)upvalue);
  }

  // another main source of roots are global variables
  markTable(&vm.globals);

  // the compiler can grab memory from the heap for literals and the constant table
  markCompilerRoots();
}

void collectGarbage() {
  // log when a collection run begins
#ifdef DEBUG_LOG_GC
  printf("-- gc begin\n");
#endif

  markRoots();

  // log when a collection run ends
#ifdef DEBUG_LOG_GC
  printf("-- gc end\n");
#endif
}

// walk the linked list and free the objects
void freeObjects() {
  Obj* object = vm.objects;
  while (object != NULL) {
    Obj* next = object->next;
    freeObject(object);
    object = next;
  }
}