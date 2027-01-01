#include <stdlib.h>
#include "vm.h"

#ifdef DEBUG_LOG_GC
#include <stdio.h>
#include "debug.h"
#endif

#include "compiler.h"
#include "memory.h"

#define GC_HEAP_GROW_FACTOR 2

void* reallocate(void* pointer, size_t oldSize, size_t newSize) {

  // adjust counter everytime we allocate or free some memory
  vm.bytesAllocated += newSize - oldSize;

  // perform garbage collection right before allocating memory
  if (newSize > oldSize) {
#ifdef DEBUG_STRESS_GC
    collectGarbage();
#endif
  }

  if (vm.bytesAllocated > vm.nextGC) {
    collectGarbage();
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

  // prevent objects in a cycle on the reference graph from being continually marked or added to the gray stack
  if (object->isMarked) return;

#ifdef DEBUG_LOG_GC
  printf("%p mark ", (void*)object);
  printValue(OBJ_VAL(object));
  printf("\n");
#endif

  object->isMarked = true;

  // tri-color allocation
  if (vm.grayCapacity < vm.grayCount + 1) {
    vm.grayCapacity = GROW_CAPACITY(vm.grayCapacity);
    // we manage the memory allocated to the gray stack, NOT the garbage collector
    vm.grayStack = (Obj**)realloc(vm.grayStack, sizeof(Obj*) * vm.grayCapacity);

    // if we can't create or grow the gray stack, fail
    if (vm.grayStack == NULL) exit(1);
  }

  vm.grayStack[vm.grayCount++] = object;
}

// ensure the value is actually on the heap
void markValue(Value value) {
  if (IS_OBJ(value)) markObject(AS_OBJ(value));
}

// trace the references that belong to a function
static void markArray(ValueArray* array) {
  for (int i = 0; i < array->count; i++) {
    markValue(array->values[i]);
  }
}

// mark off objects with no references
// we don’t set any state in the traversed object itself
// there is no direct encoding of “black” in the object’s state
// a black object is any object whose isMarked field is set and that is no longer in the gray stack
static void blackenObject(Obj* object) {

#ifdef DEBUG_LOG_GC
  printf("%p blacken ", (void*)object);
  printValue(OBJ_VAL(object));
  printf("\n");
#endif

  switch (object->type) {
    case OBJ_BOUND_METHOD: {
      // has some references, but it does not own them - therefore it frees nothing except itself
      ObjBoundMethod* bound = (ObjBoundMethod*)object;
      markValue(bound->receiver);
      markObject((Obj*)bound->method);
      break;
    }
    case OBJ_CLASS: {
      ObjClass* klass = (ObjClass*)object;
      markObject((Obj*)klass->name);
      markTable(&klass->methods);
      break;
    }
    case OBJ_CLOSURE: {
      ObjClosure* closure = (ObjClosure*)object;
      // trace the reference to the function it wraps in addition to the array of pointers and upvalues it captures
      markObject((Obj*)closure->function);
      for (int i = 0; i < closure->upvalueCount; i++) {
        markObject((Obj*)closure->upvalues[i]);
      }
      break;
    }
    case OBJ_FUNCTION: {
      ObjFunction* function = (ObjFunction*)object;
      // trace both the function name and the elements in its constant table
      markObject((Obj*)function->name);
      markArray(&function->chunk.constants);
      break;
    }
    case OBJ_INSTANCE: {
      // if the instance is alive, we need to keep its class around
      // we also need to keep every object referenced by the instance's fields
      // most live objects that are not roots are reachable b/c some instance refers to an object in a field
      ObjInstance* instance = (ObjInstance*)object;
      markObject((Obj*)instance->klass);
      markTable(&instance->fields);
      break;
    }
    case OBJ_UPVALUE:
      // when an upvalue is closed, it has a reference to a closed-over value
      // since hte value is no longer on the stack, we need to trace teh reference to it from the upvalue
      markValue(((ObjUpvalue*)object)->closed);
      break;
    // strings and native function objects contain no outgoing references
    // so there is nothing to traverse
    case OBJ_NATIVE:
    case OBJ_STRING:
      break;
  }
}

// return borrowed bits back to the OS
static void freeObject(Obj* object) {
#ifdef DEBUG_LOG_GC
  printf("%p free type %d\n", (void*)object, object->type);
#endif

  switch (object->type) {
    case OBJ_BOUND_METHOD:
      FREE(ObjBoundMethod, object);
      break;
    case OBJ_CLASS: {
      ObjClass* klass = (ObjClass*)object;
      freeTable(&klass->methods);
      FREE(ObjClass, object);
      break;
    }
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
    case OBJ_INSTANCE: {
      ObjInstance* instance = (ObjInstance*)object;
      // only free the table itself, not its entries since there may be other references to those objects
      // if there are no other references, we cna count on the garbage collector to take care of them
      freeTable(&instance->fields);
      FREE(ObjInstance, object);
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

  // make the `init` string a root so it does not get collected
  markObject((Obj*)vm.initString);
}

// until the stack empties, keep pulling out gray objects, traversing references, and marking them black
static void traceReferences() {
  while (vm.grayCount > 0) {
    Obj* object = vm.grayStack[--vm.grayCount];
    blackenObject(object);
  }
}

static void sweep() {
  Obj* previous = NULL;
  Obj* object = vm.objects;

  // walk thru the linked list of every heap object
  while (object != NULL) {

    // object is marked (black) ignore and move past it
    if (object->isMarked) {
      // unmark for the next collection cycle
      object->isMarked = false;

      previous = object;
      object = object->next;
    } else {
      // if unmarked (white) unlink and free its memory
      Obj* unreached = object;
      object = object->next;
      if (previous != NULL) {
        previous->next = object;
      } else {
        vm.objects = object;
      }
      freeObject(unreached);
    }
  }
}

void collectGarbage() {
  // log when a collection run begins
#ifdef DEBUG_LOG_GC
  printf("-- gc begin\n");
  size_t before = vm.bytesAllocated;
#endif

  markRoots();
  traceReferences();

  // check string table as well
  tableRemoveWhite(&vm.strings);

  // remove `white` objects
  sweep();

  vm.nextGC = vm.bytesAllocated * GC_HEAP_GROW_FACTOR;

  // log when a collection run ends
#ifdef DEBUG_LOG_GC
  printf("-- gc end\n");
  printf("   collected %zu bytes (from %zu to %zu) next at %zu\n",
    before - vm.bytesAllocated, before, vm.bytesAllocated, vm.nextGC);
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

  free(vm.grayStack);
}