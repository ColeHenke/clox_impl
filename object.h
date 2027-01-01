#ifndef CLOX_IMPL_OBJECT_H
#define CLOX_IMPL_OBJECT_H

#include "chunk.h"
#include "common.h"
#include "table.h"
#include "value.h"

#define OBJ_TYPE(value) (AS_OBJ(value)->type)

#define IS_BOUND_METHOD(value) isObjType(value, OBJ_BOUND_METHOD)

#define IS_CLASS(value) isObjType(value, OBJ_CLASS)

#define IS_CLOSURE(value) isObjType(value, OBJ_CLOSURE)

// make sure value is a function
#define IS_FUNCTION(value) isObjType(value, OBJ_FUNCTION)

#define IS_INSTANCE(value) isObjType(value, OBJ_INSTANCE)

#define IS_NATIVE(value) isObjType(value, OBJ_NATIVE)

// determine if casts from Obj* to ObjString* are safe
#define IS_STRING(value) isObjType(value, OBJ_STRING)

#define AS_BOUND_METHOD(value) ((ObjBoundMethod*)AS_OBJ(value))

#define AS_CLASS(value) ((ObjClass*)AS_OBJ(value))

#define AS_CLOSURE(value) ((ObjClosure*)AS_OBJ(value))

// cast Value to an ObjFunction pointer
#define AS_FUNCTION(value) ((ObjFunction*)AS_OBJ(value))

#define AS_INSTANCE(value) ((ObjInstance*)AS_OBJ(value))

#define AS_NATIVE(value) (((ObjNative*)AS_OBJ(value))->function)

// take a Value that is expected to contain a pointer to a valid ObjString on the heap add retune a ObjString*
// the second on steps thru that ot return the char array
#define AS_STRING(value) ((ObjString*)AS_OBJ(value))
#define AS_CSTRING(value) (((ObjString*)AS_OBJ(value))->chars)

typedef enum {
  OBJ_BOUND_METHOD,
  OBJ_CLASS,
  OBJ_CLOSURE,
  OBJ_FUNCTION,
  OBJ_INSTANCE,
  OBJ_NATIVE,
  OBJ_STRING,
  OBJ_UPVALUE
} ObjType;

struct Obj {
  ObjType type;
  bool isMarked;
  // points to the next Obj in the chain
  struct Obj* next;
};

typedef struct {
  Obj obj;
  int arity; // number of parameters the function expects
  int upvalueCount;
  Chunk chunk;
  ObjString* name;
} ObjFunction;

typedef Value (*NativeFn)(int argCount, Value* args);

typedef struct {
  Obj obj;
  NativeFn function;
} ObjNative;

struct ObjString {
  Obj obj;
  int length;
  char* chars;
  // cache the strings hash code
  uint32_t hash;
};

typedef struct ObjUpvalue {
  Obj obj;
  Value* location; // points to the closed-over variable
  Value closed;
  struct ObjUpvalue* next; // holds locals that are allocated on the heap - linked list
} ObjUpvalue;

typedef struct {
  Obj obj;
  ObjFunction* function;
  ObjUpvalue** upvalues;
  int upvalueCount; // this is redundant since the count is also stored in the ObjFunction that is referenced by
                    //    the ObjClosure - it's for the GC - it may need to know the upvalue array size
                    //    after the closure's ObjFunction has already been freed
} ObjClosure;

typedef struct {
  Obj obj;
  ObjString* name;
  Table methods;
} ObjClass;

typedef struct {
  Obj obj;
  ObjClass* klass; // instances know their class
  Table fields; // each class instance will store its fields via a hash table
} ObjInstance;

// wraps receiver and the method closure together
typedef struct {
  Obj obj;
  Value receiver;
  ObjClosure* method;
} ObjBoundMethod;

ObjBoundMethod* newBoundMethod(Value receiver, ObjClosure* method);
ObjClass* newClass(ObjString* name);
ObjClosure* newClosure(ObjFunction* function);
ObjFunction* newFunction();
ObjInstance* newInstance(ObjClass* klass);
ObjNative* newNative(NativeFn function);
ObjString* takeString(char* chars, int length);
ObjString* copyString(const char* chars, int length);
ObjUpvalue* newUpvalue(Value* slot);
void printObject(Value value);

// have this logic in a separate function because it uses `value` twice
// since macros are expanded by inserting the argument expression every place the parameter name appears
//    in the body. if a macro uses a parameter more that once, the expression is evaluated multiple times
static inline bool isObjType(Value value, ObjType type) {
  return IS_OBJ(value) && AS_OBJ(value)->type == type;
}

#endif //CLOX_IMPL_OBJECT_H
