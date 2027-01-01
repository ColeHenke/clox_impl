#ifndef CLOX_IMPL_VM_H
#define CLOX_IMPL_VM_H

#include "chunk.h"
#include "object.h"
#include "table.h"
#include "value.h"

#define FRAMES_MAX 64

// define STACK_MAX to ensure there are plenty of stack slots
#define STACK_MAX (FRAMES_MAX * UINT8_COUNT)

// tracking function invocation properties of a single ongoing function call
// locals and and where the caller should resume
// created each time a function is called
typedef struct {
  ObjClosure* closure; // pointer to the function/closure being called
                         //   will be used to look up constants an' stuff

  uint8_t* ip; // instead of storing the the return address in the callee's frame, the caller
               //   the caller stores its own ip. when returning, the vm jumps to the the ip of the
               //   caller's CallFrame and resume from there

  Value* slots; // points int the the vm value stack at the first slot that this function can use
} CallFrame; // represents a singe function call

typedef struct {
  // each call frome has its own ip and its own pointer to the executing ObjFunction
  CallFrame frames[FRAMES_MAX];

  // stores height of the current CallFrame stack
  int frameCount;

  Value stack[STACK_MAX];
  Value* stackTop;

  // globals must persist as long as the program runs, so store them in the vm
  Table globals;
  Table strings;

  // head of the linked list of upvalues on the heap
  ObjUpvalue* openUpvalues;

  ObjString* initString;

  // tuning the GC
  size_t bytesAllocated; // total number of bytes of managed memory the vm has allocated
  size_t nextGC; // threshold that triggers the next collection cycle

  // pointer to head of intrusive list
  Obj* objects;

  // tri-color memory allocation values
  int grayCount;
  int grayCapacity;
  Obj** grayStack;
} VM;

typedef enum {
  INTERPRET_OK,
  INTERPRET_COMPILE_ERROR,
  INTERPRET_RUNTIME_ERROR
} InterpretResult;

extern VM vm;

void initVM();
void freeVM();
InterpretResult interpret(const char* source);

void push(Value value);
Value pop();


#endif //CLOX_IMPL_VM_H
