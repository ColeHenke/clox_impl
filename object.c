#include <stdio.h>
#include <string.h>

#include "memory.h"
#include "object.h"
#include "table.h"
#include "value.h"
#include "vm.h"

#define ALLOCATE_OBJ(type, objectType) \
    (type*)allocateObject(sizeof(type), objectType)

// allocate an object of a given size on the heap
// size is not just the object - it includes room for extra payload fields
static Obj* allocateObject(size_t size, ObjType type) {
  Obj* object = (Obj*)reallocate(NULL, 0, size);
  object->type = type;
  object->isMarked = false;

  // insert an Obj to the intrusive list
  object->next = vm.objects;
  vm.objects = object;

#ifdef DEBUG_LOG_GC
  printf("%p allocate %zu for %d\n", (void*)object, size, type);
#endif

  return object;
}

// store the given closure and receiver
ObjBoundMethod* newBoundMethod(Value receiver, ObjClosure* method) {
  ObjBoundMethod* bound = ALLOCATE_OBJ(ObjBoundMethod, OBJ_BOUND_METHOD);
  bound->receiver = receiver;
  bound->method = method;
  return bound;
}

ObjClass* newClass(ObjString* name) {
  ObjClass* klass = ALLOCATE_OBJ(ObjClass, OBJ_CLASS);
  klass->name = name;
  initTable(&klass->methods);
  return klass;
}

ObjClosure* newClosure(ObjFunction* function) {
  ObjUpvalue** upvalues = ALLOCATE(ObjUpvalue*, function->upvalueCount);
  for (int i = 0; i < function->upvalueCount; i++) {
    // initialize to NULL so the GC never sees uninitialized memory
    upvalues[i] = NULL;
  }

  ObjClosure* closure = ALLOCATE_OBJ(ObjClosure, OBJ_CLOSURE);
  closure->function = function;
  closure->upvalues = upvalues;
  closure->upvalueCount = function->upvalueCount;
  return closure;
}

ObjFunction* newFunction() {
  ObjFunction* function = ALLOCATE_OBJ(ObjFunction, OBJ_FUNCTION);
  // function is set up as a blank state
  function->arity = 0;
  function->upvalueCount = 0;
  function->name = NULL;
  initChunk(&function->chunk);
  return function;
}

// create and object instance
// since fields are created after the instance is, the "constructor" only needs to know the class
ObjInstance* newInstance(ObjClass* klass) {
  ObjInstance* instance = ALLOCATE_OBJ(ObjInstance, OBJ_INSTANCE);
  instance->klass = klass;
  initTable(&instance->fields);
  return instance;
}

ObjNative* newNative(NativeFn function) {
  ObjNative* native = ALLOCATE_OBJ(ObjNative, OBJ_NATIVE);
  native->function = function;
  return native;
}

// create a new ObjString on the heap and initializes it's fields
static ObjString* allocateString(char* chars, int length, uint32_t hash) {
  ObjString* string = ALLOCATE_OBJ(ObjString, OBJ_STRING);
  string->length = length;
  string->chars = chars;
  string->hash = hash;

  push(OBJ_VAL(string));
  // intern every string automatically
  tableSet(&vm.strings, string, NIL_VAL);

  pop();

  return string;
}

// `FNV-1a` hashing algorithm
static uint32_t hashString(const char* key, int length) {
  // start with an initial hash value
  uint32_t hash = 2166136261u;

  // walk data to be hashed
  // for each byte or word, mix the bits in the hash value and scramble the result bits around
  // we want a uniformity in the resulting distribution of values
  for (int i = 0; i < length; i++) {
    hash ^= (uint8_t)key[i];
    hash *= 16777619;
  }
  return hash;
}

// unlike `copyString()` this takes ownership of the string given to it
ObjString* takeString(char* chars, int length) {
  uint32_t hash = hashString(chars, length);

  // look up the string in the string table first
  ObjString* interned = tableFindString(&vm.strings, chars, length, hash);

  // if found, free the memory for the passed in string
  if (interned != NULL) {
    FREE_ARRAY(char, chars, length + 1);
    return interned;
  }

  return allocateString(chars, length, hash);
}

// ObjString can't point back to the original characters in the source string
// some ObjString's are created dynamically at runtime and thus memory for it must be freed when it's no longer needed
// even string literals are added to the heap
// assumes that it cannot take ownership of the characters passed in
ObjString* copyString(const char* chars, int length) {
  uint32_t hash = hashString(chars, length);

  // look up the string in the string table first
  ObjString* interned = tableFindString(&vm.strings, chars, length, hash);

  // return a reference to the string if found
  if (interned != NULL) return interned;

  // allocate space for a new array on the heap
  char* heapChars = ALLOCATE(char, length + 1);

  // move chars to the heap
  memcpy(heapChars, chars, length);
  heapChars[length] = '\0'; // we need to terminate the string ourselves b/c the lexeme points at a range of
                            // chars inside a monolithic source string that isn't terminated
  return allocateString(heapChars, length, hash);
}

ObjUpvalue* newUpvalue(Value* slot) {
  ObjUpvalue* upvalue = ALLOCATE_OBJ(ObjUpvalue, OBJ_UPVALUE);
  upvalue->closed = NIL_VAL;
  upvalue->location = slot;
  upvalue->next = NULL;
  return upvalue;
}

static void printFunction(ObjFunction* function) {
  printf("<fn %s>", function->name->chars);
}

// print lox objects
void printObject(Value value) {
  switch (OBJ_TYPE(value)) {
    case OBJ_BOUND_METHOD:
      printFunction(AS_BOUND_METHOD(value)->method->function);
      break;
    case OBJ_CLASS:
      printf("%s", AS_CLASS(value)->name->chars);
      break;
    case OBJ_CLOSURE:
      // ObjClosure's display exactly as ObjFunction does
      printFunction(AS_CLOSURE(value)->function);
      break;
    case OBJ_FUNCTION:
      printFunction(AS_FUNCTION(value));
      break;
    case OBJ_NATIVE:
      printf("<native fn>");
      break;
    case OBJ_INSTANCE:
      printf("%s instance", AS_INSTANCE(value)->klass->name->chars);
      break;
    case OBJ_STRING:
      printf("%s", AS_CSTRING(value));
      break;
    case OBJ_UPVALUE:
      printf("upvalue");
      break;
  }
}