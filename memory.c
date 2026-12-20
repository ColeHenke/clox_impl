#include <stdlib.h>
#include "vm.h"

#ifdef DEBUG_LOG_GC
#include <stdio.h>
#include "debug.h"
#endif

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

void collectGarbage() {
  // log when a collection run begins
#ifdef DEBUG_LOG_GC
  printf("-- gc begin\n");
#endif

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