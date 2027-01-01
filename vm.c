#include "common.h"
#include "vm.h"
#include "compiler.h"
#include "debug.h"
#include "memory.h"

#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <time.h>

VM vm;

// native function - yay!
static Value clockNative(int argCount, Value* args) {
  return NUMBER_VAL((double)clock() / CLOCKS_PER_SEC);
}

static void resetStack() {
  vm.stackTop = vm.stack;

  // CallFrame is empty when vm starts up
  vm.frameCount = 0;

  // zero heap-allocated values on the heap on VM startup
  vm.openUpvalues = NULL;
}

static void runtimeError(const char* format, ...) {
  va_list args;
  va_start(args, format);
  vfprintf(stderr, format, args);
  va_end(args);
  fputs("\n", stderr);

  // print a stack trace on runtime errors
  for (int i = vm.frameCount - 1; i >= 0; i--) {
    CallFrame* frame = &vm.frames[i];
    ObjFunction* function = frame->closure->function;
    size_t instruction = frame->ip - function->chunk.code - 1;
    fprintf(stderr, "[line %d] in ",
            function->chunk.lines[instruction]);
    if (function->name == NULL) {
      fprintf(stderr, "script\n");
    } else {
      fprintf(stderr, "%s()\n", function->name->chars);
    }
  }

  resetStack();
}

// helper to defin new native functions
// takes a pointer to a c function and the name that it will be known as in Lox
static void defineNative(const char* name, NativeFn function) {
  // push to stack to prevent garbage collector from removing the allocated memory before it is used
  push(OBJ_VAL(copyString(name, (int)strlen(name))));
  push(OBJ_VAL(newNative(function)));

  // store the function in a global variable with the given name
  tableSet(&vm.globals, AS_STRING(vm.stack[0]), vm.stack[1]);

  // pop the temporarily stored values from previous now that we are done with them
  pop();
  pop();
}

static Value peek(int distance) {
  return vm.stackTop[-1 - distance];
}

static bool call(ObjClosure* closure, int argCount) {
  // if user passed in too many or too few args - error at runtime
  if (argCount != closure->function->arity) {
    runtimeError("Expected %d arguments but got %d.",
        closure->function->arity, argCount);
    return false;
  }

  // throw stack overflow errors
  if (vm.frameCount == FRAMES_MAX) {
    runtimeError("Stack overflow.");
    return false;
  }

  // initialize the next CallFrame on the stack, store a pointer to the function being called, points the frame's ip
  //    to the beginning of the function's bytecode, and sets up the `slots` pointer to give the frame its window
  //    into the stack
  CallFrame* frame = &vm.frames[vm.frameCount++];
  frame->closure = closure;
  frame->ip = closure->function->chunk.code;
  frame->slots = vm.stackTop - argCount - 1;
  return true;
}

static bool callValue(Value callee, int argCount) {
  if (IS_OBJ(callee)) {
    switch (OBJ_TYPE(callee)) {
      case OBJ_BOUND_METHOD: {
        ObjBoundMethod* bound = AS_BOUND_METHOD(callee);
        // insert receiver to slot 0 of the CallFrame
        vm.stackTop[-argCount - 1] = bound->receiver;
        return call(bound->method, argCount);
      }
        // if the value being called—the object that results when evaluating the expression to
        //    the left of the opening parenthesis—is a class, then we treat it as a constructor call
      case OBJ_CLASS: {
        ObjClass* klass = AS_CLASS(callee);
        vm.stackTop[-argCount - 1] = OBJ_VAL(newInstance(klass));

        // automatically call the constructor on new class instances
        // forward any arguments to the initializer
        Value initializer;
        if (tableGet(&klass->methods, vm.initString, &initializer)) {
          return call(AS_CLOSURE(initializer), argCount);
        }

        // if there is no initializer and there are args being passed in, error
        if (argCount != 0) {
          runtimeError("Expected 0 arguments but got %d.", argCount);
          return false;
        }

        return true;
      }
      case OBJ_CLOSURE:
        return call(AS_CLOSURE(callee), argCount);
      case OBJ_NATIVE: {
        // if a native function is called, just call it right away, get the result, and add it to the stack
        NativeFn native = AS_NATIVE(callee);
        Value result = native(argCount, vm.stackTop - argCount);
        vm.stackTop -= argCount + 1;
        push(result);
        return true;
      }
      default:
        break; // non-callable object type.
      }
  }
  runtimeError("Can only call functions and classes.");
  return false;
}

// combines the logic of how the vm implements the `OP_GET_PROPERTY` and `OP_CALL` instructions
// 1. look up method in the class's method table. error and exit if it does not exist
// 2. take the method's closure and put it on the CallFrame stack
static bool invokeFromClass(ObjClass* klass, ObjString* name, int argCount) {
  Value method;
  if (!tableGet(&klass->methods, name, &method)) {
    runtimeError("Undefined property '%s'.", name->chars);
    return false;
  }
  return call(AS_CLOSURE(method), argCount);
}

// grab the receiver off the stack and look at the args passed to the method
// cast the object to an instance and invoke the method on it
static bool invoke(ObjString* name, int argCount) {
  Value receiver = peek(argCount);

  // if this is called on a noninstance, error
  if (!IS_INSTANCE(receiver)) {
    runtimeError("Only instances have methods.");
    return false;
  }

  ObjInstance* instance = AS_INSTANCE(receiver);

  // before looking up a method on the instance’s class, we look for a field with the same name
  // if we find a field, then we store it on the stack in place of the receiver, under the argument list
  // then we try to call that field’s value like the callable that it hopefully is
  Value value;
  if (tableGet(&instance->fields, name, &value)) {
    vm.stackTop[-argCount - 1] = value;
    return callValue(value, argCount);
  }

  return invokeFromClass(instance->klass, name, argCount);
}

// look for a method with the given name in the class's method table
// report a runtime error if one isn't found, report a runtime error
static bool bindMethod(ObjClass* klass, ObjString* name) {
  Value method;
  if (!tableGet(&klass->methods, name, &method)) {
    runtimeError("Undefined property '%s'.", name->chars);
    return false;
  }

  // wrap method in a new ObjBoundMethod and replace the instance at the top of the stack
  ObjBoundMethod* bound = newBoundMethod(peek(0), AS_CLOSURE(method));
  pop();
  push(OBJ_VAL(bound));
  return true;
}

// need to grabs
static ObjUpvalue* captureUpvalue(Value* local) {
  // whenever we close over a local variable, we need to see if it exists already on the linked list
  ObjUpvalue* prevUpvalue = NULL;
  ObjUpvalue* upvalue = vm.openUpvalues;
  // start at the head of the list which is the upvalue closest to the top of the stack
  // track the previous upvalue in case the we need to do an insertion
  // three reasons for exiting the loop
  //   1. local slot is stopped at the one that we are looking for
  //   2. we looked thru all the upvalues
  //   3. we found an upvalue whose local slot is below the one that we are looking for
  //      since the list is sorted, that means that we've gone past the slot that we are looking for, so there
  //          must not be an existing upvalue for it
  while (upvalue != NULL && upvalue->location > local) {
    prevUpvalue = upvalue;
    upvalue = upvalue->next;
  }

  if (upvalue != NULL && upvalue->location == local) {
    return upvalue;
  }

  ObjUpvalue* createdUpvalue = newUpvalue(local);

  // in the event of 2 or 3, create a new upvalue for our local slot and insert it into the list
  createdUpvalue->next = upvalue;

  if (prevUpvalue == NULL) {
    vm.openUpvalues = createdUpvalue;
  } else {
    prevUpvalue->next = createdUpvalue;
  }

  return createdUpvalue;
}

// takes a pointer to a stack slot
// closes every value it can find that points to the stack slot (or any slot above it on the stack)
static void closeUpvalues(Value* last) {
  // walk the list of open upvalues, top to bottom
  // if an upvalue's location points into the range of slots we're closing, we close the upvalue
  // otherwise, when reaching an upvalue outside the range, we stop
  while (vm.openUpvalues != NULL && vm.openUpvalues->location >= last) {
    ObjUpvalue* upvalue = vm.openUpvalues;
    // to close an upvalue, copy the variable's value into the `closed` field
    upvalue->closed = *upvalue->location;
    // and then update the location to the the ObjUpvalues own `closed` field
    upvalue->location = &upvalue->closed;
    vm.openUpvalues = upvalue->next;
  }
}

static void defineMethod(ObjString* name) {
  Value method = peek(0);
  ObjClass* klass = AS_CLASS(peek(1));
  tableSet(&klass->methods, name, method);
  pop();
}

static bool isFalsey(Value value) {
  return IS_NIL(value) || (IS_BOOL(value) && !AS_BOOL(value));
}

static void concatenate() {
  ObjString* b = AS_STRING(peek(0));
  ObjString* a = AS_STRING(peek(1));

  int length = a->length + b->length;
  char* chars = ALLOCATE(char, length + 1);
  memcpy(chars, a->chars, a->length);
  memcpy(chars + a->length, b->chars, b->length);
  chars[length] = '\0';

  ObjString* result = takeString(chars, length);
  pop();
  pop();
  push(OBJ_VAL(result));
}

void initVM() {
  resetStack();

  // no allocated objects on vm start
  vm.objects = NULL;

  vm.bytesAllocated = 0;
  vm.nextGC = 1024 * 1024; // arbitrary value

  initTable(&vm.globals);

  vm.grayCount = 0;
  vm.grayCapacity = 0;
  vm.grayStack = NULL;

  // no string interned yet upon vm creation
  initTable(&vm.strings);

  // zero out the field since the result of `copyString` can trigger the GC, theoretically reading
  //    `vm.initString` before it is initialized
  vm.initString = NULL;

  // intern the `init` method - looking that up needs to be fast
  vm.initString = copyString("init", 4);

  defineNative("clock", clockNative);
}

void freeVM() {
  freeTable(&vm.globals);
  // no more need for interned strings
  freeTable(&vm.strings);

  vm.initString = NULL;

  freeObjects();
}

static InterpretResult run() {
  // store the current topmost CallFrame in a local variable
  // this will be used to access the instruction pointer now that it resides in a CallFrame
  CallFrame* frame = &vm.frames[vm.frameCount - 1];
#define READ_BYTE() (*frame->ip++)

#define READ_SHORT() \
    (frame->ip += 2, \
    (uint16_t)((frame->ip[-2] << 8) | frame->ip[-1]))

// reads the next byte from the bytecode and looks up the corresponding value in the chunk's constant table
#define READ_CONSTANT() (frame->closure->function->chunk.constants.values[READ_BYTE()])

// reads a one-byte operand from he bytecode chunk
// that gets treated as an index into the chunk's constant table and returns a string at that index
#define READ_STRING() AS_STRING(READ_CONSTANT())
#define BINARY_OP(valueType, op) \
  do { \
  if (!IS_NUMBER(peek(0)) || !IS_NUMBER(peek(1))) { \
        runtimeError("Operands must be numbers."); \
        return INTERPRET_RUNTIME_ERROR; \
    } \
    double b = AS_NUMBER(pop()); \
    double a = AS_NUMBER(pop()); \
    push(valueType(a op b)); \
  } while (false)
  for (;;) {
#ifdef DEBUG_TRACE_EXECUTION
    printf("          ");
    for (Value* slot = vm.stack; slot < vm.stackTop; slot++) {
      printf("[ ");
      printValue(*slot);
      printf(" ]");
    }
    printf("\n");

    disassembleInstruction(&frame->closure->function->chunk, (int)(frame->ip - frame->closure->function->chunk.code));
#endif // DEBUG_TRACE_EXECUTION

    uint8_t instruction;
    switch (instruction = READ_BYTE()) {
    case OP_CONSTANT: {
      Value constant = READ_CONSTANT();
      push(constant);
      break;
    }
    case OP_NIL:
      push(NIL_VAL);
      break;
    case OP_TRUE:
      push(BOOL_VAL(true));
      break;
    case OP_FALSE:
      push(BOOL_VAL(false));
      break;
    case OP_POP:
      pop();
      break;
    case OP_GET_LOCAL: {
      uint8_t slot = READ_BYTE();
      // slot is relative from the beginning of the frame
      push(frame->slots[slot]);
      break;
    }
    case OP_SET_LOCAL: {
      // take an assigned value from the top of the stack and store it in the stack slot corresponding to the
      //    local variable - doesn't pop that value from teh stack.
      // assignment is an expression (which must produce a value) - the value of the an assignment is the assigned value
      //    itself, so it stays on the stack
      uint8_t slot = READ_BYTE();
      frame->slots[slot] = peek(0);
      break;
    }
    case OP_GET_GLOBAL: {
      ObjString* name = READ_STRING();
      Value value;
      if (!tableGet(&vm.globals, name, &value)) {
        runtimeError("Undefined variable '%s'.", name->chars);
        return INTERPRET_RUNTIME_ERROR;
      }
      push(value);
      break;
    }
    case OP_DEFINE_GLOBAL: {
      ObjString* name = READ_STRING();
      tableSet(&vm.globals, name, peek(0));
      pop();
      break;
    }
    case OP_SET_GLOBAL: {
      ObjString* name = READ_STRING();

      // setting a var doesn't pop a value from the stack
      // since assignment is an expression, the value needs to stay there in case the assignment is nested in
      //    a larger expression
      if (tableSet(&vm.globals, name, peek(0))) {
        // remove zombie value from the table
        tableDelete(&vm.globals, name);

        // if var doesn't exist, error - implicit var declaration is not allowed
        runtimeError("Undefined variable '%s'.", name->chars);
        return INTERPRET_RUNTIME_ERROR;
      }
      break;
    }
    case OP_GET_UPVALUE: {
      uint8_t slot = READ_BYTE();
      push(*frame->closure->upvalues[slot]->location);
      break;
    }
    case OP_SET_UPVALUE: {
      uint8_t slot = READ_BYTE();
      *frame->closure->upvalues[slot]->location = peek(0);
      break;
    }
    case OP_GET_PROPERTY: {
      // when a property access instruction executes, the instance is on the top of the stack
      // the instruction's job is to find a field or method with the given name and replace the top of the
      //    stack with the accessed property
      // fields take priority over and shadow methods, so we look for a field first
      if (!IS_INSTANCE(peek(0))) {
        runtimeError("Only instances have properties.");
        return INTERPRET_RUNTIME_ERROR;
      }

      ObjInstance* instance = AS_INSTANCE(peek(0));
      ObjString* name = READ_STRING();

      Value value;
      // read the field name from the constant pool and look it up in the instance’s field table if it exists
      if (tableGet(&instance->fields, name, &value)) {
        pop(); // instance.
        push(value);
        break;
      }

      if (!bindMethod(instance->klass, name)) {
        // if the field doesn't exist on the instance, runtime error
        return INTERPRET_RUNTIME_ERROR;
      }
      break;
    }
    case OP_SET_PROPERTY: {
      if (!IS_INSTANCE(peek(1))) {
        runtimeError("Only instances have fields.");
        return INTERPRET_RUNTIME_ERROR;
      }
      
      ObjInstance* instance = AS_INSTANCE(peek(1));
      tableSet(&instance->fields, READ_STRING(), peek(0));
      Value value = pop();
      pop();
      push(value);
      break;
    }
    case OP_EQUAL: {
      Value b = pop();
      Value a = pop();
      push(BOOL_VAL(valuesEqual(a, b)));
      break;
    }
    case OP_GREATER:
      BINARY_OP(BOOL_VAL, >);
      break;
    case OP_LESS:
      BINARY_OP(BOOL_VAL, <);
      break;
    case OP_ADD: {
      if (IS_STRING(peek(0)) && IS_STRING(peek(1))) {
        concatenate();
      } else if (IS_NUMBER(peek(0)) && IS_NUMBER(peek(1))) {
        double b = AS_NUMBER(pop());
        double a = AS_NUMBER(pop());
        push(NUMBER_VAL(a + b));
      } else {
        runtimeError(
            "Operands must be two numbers or two strings.");
        return INTERPRET_RUNTIME_ERROR;
      }
      break;
    }
    case OP_SUBTRACT:
      BINARY_OP(NUMBER_VAL, -);
      break;
    case OP_MULTIPLY:
      BINARY_OP(NUMBER_VAL, *);
      break;
    case OP_DIVIDE:
      BINARY_OP(NUMBER_VAL, /);
      break;
    case OP_NOT:
      push(BOOL_VAL(isFalsey(pop())));
      break;
    case OP_NEGATE:
      // we can no longer assume that values on the stack are numbers
      // we need make sure the Value is that type or stop the interpreter
      if (!IS_NUMBER(peek(0))) {
        runtimeError("Operand must be a number.");
        return INTERPRET_RUNTIME_ERROR;
      }
      push(NUMBER_VAL(-AS_NUMBER(pop())));
      break;
    case OP_PRINT: {
      printValue(pop());
      printf("\n");
      break;
    }
    case OP_JUMP: {
      uint16_t offset = READ_SHORT();
      frame->ip += offset;
      break;
    }
    case OP_JUMP_IF_FALSE: {
      // grab the next two bytes from the chunk and build a 16-bit unsigned int
      uint16_t offset = READ_SHORT();

      // if the condition is falsey, apply the jump offset to the instruction pointer
      // if doesn't pop the value form the stack - that will need to be done later
      if (isFalsey(peek(0))) frame->ip += offset;
      break;
    }
    case OP_LOOP: {
      uint16_t offset = READ_SHORT();
      frame->ip -= offset;
      break;
    }
    case OP_CALL: {
      int argCount = READ_BYTE();
      if (!callValue(peek(argCount), argCount)) {
        return INTERPRET_RUNTIME_ERROR;
      }
      // point the frame to the newest created CallFrame on the stack
      frame = &vm.frames[vm.frameCount - 1];
      break;
    }
    case OP_INVOKE: {
      // look up the method name and arg count, pass both to `invoke`
      // if invocation succeeds, then there is a new CallFrame on the stack,
      //    so we refresh the cached copy of the current frame in frame
      ObjString* method = READ_STRING();
      int argCount = READ_BYTE();
      if (!invoke(method, argCount)) {
        return INTERPRET_RUNTIME_ERROR;
      }
      frame = &vm.frames[vm.frameCount - 1];
      break;
    }
    case OP_CLOSURE: {
      // load compiled function to the constant table, wrap th function in a new ObjClosure and push the result
      //    onto the stack
      ObjFunction* function = AS_FUNCTION(READ_CONSTANT());
      ObjClosure* closure = newClosure(function);
      push(OBJ_VAL(closure));

      // iterate over each upvalue the closer expects. for each, read a pair of operand bytes
      for (int i = 0; i < closure->upvalueCount; i++) {
        uint8_t isLocal = READ_BYTE();
        uint8_t index = READ_BYTE();
        if (isLocal) {
          // if the upvalue closes over a local variable in the enclosing function, delegate to `captureUpvalues`
          // pass in a pointer to the captured local's slot in the surrounding function's stack window offsetting
          //    by index moves that to the local slot that we want to capture
          closure->upvalues[i] = captureUpvalue(frame->slots + index);
        } else {
          // otherwise, capture an upvalue from the surrounding function.
          // at this moment in time, the current function is the surrounding one which means the current function's
          //    closure is stored in the CallFrame at the top of the callstack. it can be read from the `frame`
          //    local variable
          closure->upvalues[i] = frame->closure->upvalues[index];
        }
      }
      break;
    }
    case OP_CLOSE_UPVALUE:
      // when we hit this instruction, the value to be hoisted is at the top of the stack
      closeUpvalues(vm.stackTop - 1);
      pop(); // discard stack slot after that one is hoisted
      break;
    case OP_CLASS:
      push(OBJ_VAL(newClass(READ_STRING())));
      break;
    case OP_METHOD:
      defineMethod(READ_STRING());
      break;
    case OP_RETURN: {
      // pop the returned value that the returning function put on the stack
      Value result = pop();
      closeUpvalues(frame->slots);
      // discard the call frame for the returning function
      vm.frameCount--;

      // if that was the last CallFrame, the program is done - pop and exit
      if (vm.frameCount == 0) {
        pop();
        return INTERPRET_OK;
      }

      // discard the slots the callee was using for params and local variables
      vm.stackTop = frame->slots;

      // add the return value to a new, lower spot on the stack
      push(result);

      // update the cached fram pointer
      frame = &vm.frames[vm.frameCount - 1];
      break;
      }
    }
  }
#undef READ_BYTE
#undef READ_SHORT
#undef READ_CONSTANT
#undef READ_STRING
#undef BINARY_OPœ
}

InterpretResult interpret(const char* source) {
  // pass source code to the compiler and receive an ObjFunction with the top level code
  ObjFunction* function = compile(source);
  if (function == NULL) return INTERPRET_COMPILE_ERROR;

  // if no compile errors, put initial function on the stack to execute it
  // in the new CallFrame, point to the function, initialize its ip to point to the beginning of the function's
  //    bytecode, and set up it's stack window to start at the bottom of the vm's value stack
  push(OBJ_VAL(function));
  ObjClosure* closure = newClosure(function);
  pop();
  push(OBJ_VAL(closure));
  call(closure, 0);

  return run();
}

void push(Value value) {
  *vm.stackTop = value;
  vm.stackTop++;
}

Value pop() {
  vm.stackTop--;
  return *vm.stackTop;
}

