#include <stdio.h>
#include <stdlib.h>

#include "common.h"
#include "compiler.h"

#include <string.h>

#include "memory.h"
#include "scanner.h"

#ifdef DEBUG_PRINT_CODE
#include "debug.h"
#endif

typedef struct {
  Token current;
  Token previous;
  bool hadError;
  // since c doesn't have exceptions, this flag will be used to suppress any cascaded errors until a
  //    `synchronization point` is reached, which will be statement boundaries in this case
  bool panicMode;
} Parser;

typedef enum {
  PREC_NONE,
  PREC_ASSIGNMENT,  // =
  PREC_OR,          // or
  PREC_AND,         // and
  PREC_EQUALITY,    // == !=
  PREC_COMPARISON,  // < > <= >=
  PREC_TERM,        // + -
  PREC_FACTOR,      // * /
  PREC_UNARY,       // ! -
  PREC_CALL,        // . ()
  PREC_PRIMARY
} Precedence;

typedef void (*ParseFn)(bool canAssign);

typedef struct {
  ParseFn prefix;
  ParseFn infix;
  Precedence precedence;
} ParseRule;

typedef struct {
  Token name;
  // scope depth of where the var was declared
  int depth;
  bool isCaptured; // is this local captured by an UpValue
} Local;

typedef struct {
  uint8_t index; // what slot the upvalue is capturing
  bool isLocal;
} Upvalue;

// lets the compiler tell when it's compiling top-level code versus the body of a function or which type of function
typedef enum {
  TYPE_FUNCTION,
  TYPE_INITIALIZER,
  TYPE_METHOD,
  TYPE_SCRIPT
} FunctionType;

// local var state
typedef struct Compiler { // give the name `Compiler` to the struct so that it can be sued for the `enclosing`
                          //    field's type
  // treat series of nested Compiler struct like a stack
  // each Compiler will point back to the one that encloses it back to the root Compiler
  struct Compiler* enclosing;
  ObjFunction* function;
  FunctionType type;

  Local locals[UINT8_COUNT];
  // locals in scope (duh)
  int localCount;

  Upvalue upvalues[UINT8_COUNT];

  // how many scopes deep are we?
  int scopeDepth;
} Compiler;

// represents the current, innermost class being compiled
typedef struct ClassCompiler {
  struct ClassCompiler* enclosing;
} ClassCompiler;

Parser parser;

Compiler* current = NULL;

ClassCompiler* currentClass = NULL;

// every place in the compiler that writes to the Chunk must go thru the `function` pointer
// the current chunk is always the chunk owned by the function we’re in the middle of compiling
static Chunk* currentChunk() {
  return &current->function->chunk;
}

static void errorAt(Token* token, const char* message) {
  // if parser is in panic mode, don't return any more error info
  if (parser.panicMode) return;

  parser.panicMode = true;
  // print where the error occurred
  fprintf(stderr, "[line %d] Error", token->line);

  // show lexeme is human-readable
  if (token->type == TOKEN_EOF) {
    fprintf(stderr, " at end");
  } else if (token->type == TOKEN_ERROR) {
    // noop
  } else {
    fprintf(stderr, " at '%.*s'", token->length, token->start);
  }

  // print error message itself
  fprintf(stderr, ": %s\n", message);

  // records if any errors occurred during compilation (duh)
  parser.hadError = true;
}

// error at previous token - more common than error at current token
static void error(const char* message) {
  errorAt(&parser.previous, message);
}

// error on current token
static void errorAtCurrent(const char* message) {
  errorAt(&parser.current, message);
}

static void advance() {
  // good for getting the lexeme after matching a token
  parser.previous = parser.current;

  for (;;) {
    parser.current = scanToken();
    // since clox doesn't report lexical errors, the parser must report them
    if (parser.current.type == TOKEN_ERROR) break;
    errorAtCurrent(parser.current.start);
  }
}

static void consume(TokenType type, const char* message) {
  // if token type is not the expected type, error
  if (parser.current.type == type) {
    advance();
    return;
  }

  errorAtCurrent(message);
}

// check token type against current token
// return true if they match, false otherwise
static bool check(TokenType type) {
  return parser.current.type == type;
}

// if the current token has the given type, consume and return true - otherwise return false
static bool match(TokenType type) {
  if (!check(type)) return false;
  advance();
  return true;
}

// add a single byte to the chunk - could be an opcode or an operand
static void emitByte(uint8_t byte) {
  // pass the previous line as well so token errors are associated with that line
  writeChunk(currentChunk(), byte, parser.previous.line);
}

static void emitBytes(uint8_t byte1, uint8_t byte2) {
  emitByte(byte1);
  emitByte(byte2);
}

// jump all the way back to before the loop condition after executing the body of a loop
static void emitLoop(int loopStart) {
  emitByte(OP_LOOP);

  int offset = currentChunk()->count - loopStart + 2;
  if (offset > UINT16_MAX) error("Loop body too large.");

  emitByte((offset >> 8) & 0xff);
  emitByte(offset & 0xff);
}

// returns the jump offset to skip over a block of code
// returns a 16-bit offset which allows for jumping over up to 65,535 bytes of code
static int emitJump(uint8_t instruction) {
  emitByte(instruction);
  emitByte(0xff);
  emitByte(0xff);
  return currentChunk()->count - 2;
}

static void emitReturn() {
  // if we are compiling an initializer, load slot zero instead of pushing `nil` onto the stack before returning
  if (current->type == TYPE_INITIALIZER) {
    emitBytes(OP_GET_LOCAL, 0);
  } else {
    emitByte(OP_NIL);
  }
  emitByte(OP_RETURN);
}

static uint8_t makeConstant(Value value) {
  // add the constant to the constants array
  int constant = addConstant(currentChunk(), value);

  // since we only use one byte on the index operand for the OP_CONSTANT instruction
  if (constant > UINT8_MAX) {
    error("Too many constants in one chunk.");
    return 0;
  }

  return (uint8_t)constant;
}

static void emitConstant(Value value) {
  emitBytes(OP_CONSTANT, makeConstant(value));
}

// go back into the code and replace the operand at the given location with the calculated jump offset
static void patchJump(int offset) {
  // -2 to adjust for the bytecode for the jump offset itself.
  int jump = currentChunk()->count - offset - 2;

  if (jump > UINT16_MAX) {
    error("Too much code to jump over.");
  }

  currentChunk()->code[offset] = (jump >> 8) & 0xff;
  currentChunk()->code[offset + 1] = jump & 0xff;
}

static void initCompiler(Compiler* compiler, FunctionType type) {
  // capture a reference to the no-longer-to-current Compiler
  compiler->enclosing = current;

  compiler->function = NULL;
  compiler->type = type;
  compiler->localCount = 0;
  compiler->scopeDepth = 0;

  // allocate a new function to compile into
  // function objects are is the runtime representation of a function, but we create it at compile time
  // functions are similar to string or number literals - it is a bridge between compiling and running
  // function declarations are literals, producing values of a built-in type
  // the compiler creates the function objects during compilation and they are invoked at runtime
  compiler->function = newFunction();

  current = compiler;

  // store the function name from the previous token
  // store a copy, since the string here must outlive the compiler and persist until runtime
  if (type != TYPE_SCRIPT) {
    current->function->name = copyString(parser.previous.start, parser.previous.length);
  }

  // the `locals` array keeps track of what slots are associated with which local variables/temporaries
  // the compiler now claims stack slot zero for its use
  Local* local = &current->locals[current->localCount++];
  local->depth = 0;

  // slot zero local that the compiler initially declares is not captured
  local->isCaptured = false;

  if (type != TYPE_FUNCTION) {
    local->name.start = "this";
    local->name.length = 4;
  } else {
    local->name.start = "";
    local->name.length = 0;
  }
}

static ObjFunction* endCompiler() {
  emitReturn();

  // grab the function object from the current compiler
  ObjFunction* function = current->function;

#ifdef DEBUG_PRINT_CODE
  // only dump if the parser has errors
  if (!parser.hadError) {
    disassembleChunk(currentChunk(), function->name != NULL ? function->name->chars : "<script>");
  }
#endif

  // when a compiler finishes, pop itself off the stack by restoring the previous Compiler as the new current one
  current = current->enclosing;

  return function;
}

// enter a new local scope
static void beginScope() {
  current->scopeDepth++;
}

// exit a scope
static void endScope() {
  current->scopeDepth--;

  // remove the the variables that are declared in the scope being ended
  while (current->localCount > 0 && current->locals[current->localCount - 1].depth > current->scopeDepth) {
    // locals that were captured by upvalue need to get moved to the heap
    if (current->locals[current->localCount - 1].isCaptured) {
      emitByte(OP_CLOSE_UPVALUE);
    } else {
      emitByte(OP_POP);
    }
    current->localCount--;
  }
}

static void expression();
static ParseRule* getRule(TokenType type);
static void parsePrecedence(Precedence precedence);

// clox does not cascade call higher-precedence expression types like jlox
//    so we have this method that parses any expression at a given precedence level or higher
static void parsePrecedence(Precedence precedence) {
  advance();
  // read the next token and look up the corresponding ParseRule.
  // if there is no prefix parser, then the token must be a syntax error
  ParseFn prefixRule = getRule(parser.previous.type)->prefix;
  if (prefixRule == NULL) {
    error("Expect expression.");
    return;
  }

  // allow assigment only in top level expressions or when parsing and assignment expression
  bool canAssign = precedence <= PREC_ASSIGNMENT;

  // call that prefix parse function and let it do its thing. that prefix parser compiles the rest
  //    of the prefix expression, consuming any other tokens it needs, and returns back
  prefixRule(canAssign);

  while (precedence <= getRule(parser.current.type)->precedence) {
    advance();
    ParseFn infixRule = getRule(parser.previous.type)->infix;
    infixRule(canAssign);
  }

  if (canAssign && match(TOKEN_EQUAL)) {
    error("Invalid assignment target.");
  }
}

// output bytecode instructions that defines the new var and stores its initial value
// the index of the variable name in the constant table is the instruction's operand
static void defineVariable(uint8_t global) {
  // no code to create a local variable at runtime - it already there as a temporary which becomes the local variable
  if (current->scopeDepth > 0) {
    return;
  }

  emitBytes(OP_DEFINE_GLOBAL, global);
}

// return the number of arguments a function is going to use
static uint8_t argumentList() {
  uint8_t argCount = 0;
  if (!check(TOKEN_RIGHT_PAREN)) {
    do {
      expression();
      if (argCount == 255) {
        error("Can't have more than 255 arguments.");
      }
      argCount++;
    } while (match(TOKEN_COMMA));
  }
  consume(TOKEN_RIGHT_PAREN, "Expect ')' after arguments.");
  return argCount;
}

// when this is called, the left expression has been compiled - at runtime, it is on the top of the stack
static void and_(bool canAssign) {
  int endJump = emitJump(OP_JUMP_IF_FALSE);

  // if execution didn't jump, value was truthy remove it since the value needs to come from the right side
  emitByte(OP_POP);
  parsePrecedence(PREC_AND);

  patchJump(endJump);
}

// takes a token and adds its lexeme to the chunk's constant table as a string
static uint8_t identifierConstant(Token* name) {
  return makeConstant(OBJ_VAL(copyString(name->start, name->length)));
}

// check if two identifiers are the same
static bool identifiersEqual(Token* a, Token* b) {
  if (a->length != b->length) return false;
  return memcmp(a->start, b->start, a->length) == 0;
}

// walk the list of locals in scope - if one has the same name as the identifier token, the identifier must refer
//    to that variable. the array walk backward to find the last declared variable in with the identifier
static int resolveLocal(Compiler* compiler, Token* name) {
  for (int i = compiler->localCount - 1; i >= 0; i--) {
    Local* local = &compiler->locals[i];
    if (identifiersEqual(name, &local->name)) {
      if (local->depth == -1) {
        error("Can't read local variable in its own initializer.");
      }
      return i;
    }
  }

  // assume that variable is a global one instead
  return -1;
}

// keep an array of upvalue structures to track closed-over identifiers that have been resolved in the body
//    of each function
// indexes in the array match the indexes where upvalues will live in an ObjClosure at runtime
// also tracks the numbers of upvalues the function uses
// return the index of the the created upvalue - which will become the operand in `OP_GET_UPVALUE` and `OP_SET_UPVALUE`
static int addUpvalue(Compiler* compiler, uint8_t index, bool isLocal) {
  int upvalueCount = compiler->function->upvalueCount;

  // prevent multiple upvalues from being created based on on one variable being referenced multiple times
  for (int i = 0; i < upvalueCount; i++) {
    Upvalue* upvalue = &compiler->upvalues[i];
    if (upvalue->index == index && upvalue->isLocal == isLocal) {
      return i;
    }
  }

  if (upvalueCount == UINT8_COUNT) {
    error("Too many closure variables in function.");
    return 0;
  }

  compiler->upvalues[upvalueCount].isLocal = isLocal;
  compiler->upvalues[upvalueCount].index = index;
  return compiler->function->upvalueCount++;
}

static int resolveUpvalue(Compiler* compiler, Token* name) {
  // base case 1
  // compiler is NULL, we are at the root compiler and therefore the variable is a global (or undefined)
  if (compiler->enclosing == NULL) return -1;

  // base case 2, look for a matching local variable in the enclosing function
  // otherwise, try to resolve the identifier as a local variable in the enclosing compiler
  int local = resolveLocal(compiler->enclosing, name);
  if (local != -1) {
    // mark a local as captured if we end up creating an upvalue for it
    compiler->enclosing->locals[local].isCaptured = true;
    return addUpvalue(compiler, (uint8_t)local, true);
  }

  // if no local variable found in the enclosing function, recurse thru the enclosing compiler chain until either
  //    it is found or it must be a global variable
  // if an upvalue is found, pass it back th the innermost
  int upvalue = resolveUpvalue(compiler->enclosing, name);
  if (upvalue != -1) {
    return addUpvalue(compiler, (uint8_t)upvalue, false);
  }

  return -1;
}

// add a local to the compiler's list of variables in the current scope
static void addLocal(Token name) {
  // can only support 256 local in scope at onc, so error is more than that are going to be added
  if (current->localCount == UINT8_COUNT) {
    error("Too many local variables in function.");
    return;
  }

  // initialize the next available local in the compiler's array of variables
  Local* local = &current->locals[current->localCount++];

  // store the variable name and the depth of the scope that owns the variable
  local->name = name;
  local->depth = -1;
  local->isCaptured = false;
}

static void markInitialized() {
  // a top-level function declaration will call this function in that case, there is no local variable to
  //    be marked as initialized - the function is bound to a global variable
  if (current->scopeDepth == 0) return;
  current->locals[current->localCount - 1].depth = current->scopeDepth;
}

// record the existence of a local variable
static void declareVariable() {
  // if in global scope, just bail
  if (current->scopeDepth > 0) {
    markInitialized();
    return;
  }

  Token* name = &parser.previous;

  // look backwards to see if a variable is declared in the same scope more than once
  for (int i = current->localCount - 1; i >= 0; i--) {
    Local* local = &current->locals[i];
    if (local->depth != -1 && local->depth < current->scopeDepth) {
      break;
    }

    if (identifiersEqual(name, &local->name)) {
      error("Already a variable with this name in this scope.");
    }
  }

  addLocal(*name);
}

// requires the next token to be an identifier
static uint8_t parseVariable(const char* errorMessage) {
  consume(TOKEN_IDENTIFIER, errorMessage);

  declareVariable();
  // locals aren't hooked up by name - no need to add the variable name into the constant table
  // if in a local scope return a dummy index var instead
  if (current->scopeDepth > 0) return 0;

  return identifierConstant(&parser.previous);
}

static ParseRule* getRule(TokenType type) {
  return &rules[type];
}

// compile the right operand, then emit the binary operation bytecode
static void binary(bool canAssign) {
  TokenType operatorType = parser.previous.type;
  ParseRule* rule = getRule(operatorType);
  parsePrecedence((Precedence)(rule->precedence + 1));

  switch (operatorType) {
  case TOKEN_BANG_EQUAL:    emitBytes(OP_EQUAL, OP_NOT); break;
  case TOKEN_EQUAL_EQUAL:   emitByte(OP_EQUAL); break;
  case TOKEN_GREATER:       emitByte(OP_GREATER); break;
  case TOKEN_GREATER_EQUAL: emitBytes(OP_LESS, OP_NOT); break;
  case TOKEN_LESS:          emitByte(OP_LESS); break;
  case TOKEN_LESS_EQUAL:    emitBytes(OP_GREATER, OP_NOT); break;
  case TOKEN_PLUS:          emitByte(OP_ADD); break;
  case TOKEN_MINUS:         emitByte(OP_SUBTRACT); break;
  case TOKEN_STAR:          emitByte(OP_MULTIPLY); break;
  case TOKEN_SLASH:         emitByte(OP_DIVIDE); break;
  default: return; // unreachable.
  }
}

// emit `OP_CALL` to invoke a function using the argument count as an operand
static void call(bool canAssign) {
  uint8_t argCount = argumentList();
  emitBytes(OP_CALL, argCount);
}

static void dot(bool canAssign) {
  consume(TOKEN_IDENTIFIER, "Expect property name after '.'.");

  // load token's lexeme into the constant table as a string so that the name is available at runtime
  uint8_t name = identifierConstant(&parser.previous);

  if (canAssign && match(TOKEN_EQUAL)) {
    expression();
    emitBytes(OP_SET_PROPERTY, name);
  } else if (match(TOKEN_LEFT_PAREN)) {
    // emit an instruction to combine `OP_GET_PROPERTY` and `OP_CALL`
    uint8_t argCount = argumentList();
    emitBytes(OP_INVOKE, name);
    emitByte(argCount);
  } else {
    emitBytes(OP_GET_PROPERTY, name);
  }
}

static void literal(bool canAssign) {
  switch (parser.previous.type) {
  case TOKEN_FALSE: emitByte(OP_FALSE); break;
  case TOKEN_NIL: emitByte(OP_NIL); break;
  case TOKEN_TRUE: emitByte(OP_TRUE); break;
  default: return; // unreachable
  }
}

static void expression() {
  parsePrecedence(PREC_ASSIGNMENT);
}

static void statement();
static void declaration();

// parse the rest of the block after consuming the initial curly brace
static void block() {
  // keep parsing until a closing brace is found
  while (!check(TOKEN_RIGHT_BRACE) && !check(TOKEN_EOF)) {
    declaration();
  }

  consume(TOKEN_RIGHT_BRACE, "Expect '}' after block.");
}

static void namedVariable(Token name, bool canAssign) {
  // instead of hardcoding the bytecode emitted for assignment, use some C variables
  uint8_t getOp, setOp;
  int arg = resolveLocal(current, &name);
  // try to find a local with the given name - if found, use instructions for working with locals
  if (arg != -1) {
    getOp = OP_GET_LOCAL;
    setOp = OP_SET_LOCAL;
    // look for a local variable in a surrounding function. return the upvalue index if found
    // if one is not found, return -1
  } else if ((arg = resolveUpvalue(current, &name)) != -1) {
    getOp = OP_GET_UPVALUE;
    setOp = OP_SET_UPVALUE;
    // otherwise, assume it's global and use corresponding bytecode for handling them
  } else {
    arg = identifierConstant(&name);
    getOp = OP_GET_GLOBAL;
    setOp = OP_SET_GLOBAL;
  }

  if (canAssign && match(TOKEN_EQUAL)) {
    // if the token after an identifier expression is an equal sign, then we compile the assigned value
    //    and emit and assignment instruction
    expression();
    emitBytes(setOp, (uint8_t)arg);
  } else {
    emitBytes(getOp, (uint8_t)arg);
  }
}

static void function(FunctionType type) {
  // to handle compiling functions nested within each other, create a separate Compiler for each
  //    function being compiled
  Compiler compiler;

  // set that compiler to the current one
  initCompiler(&compiler, type);
  beginScope();

  consume(TOKEN_LEFT_PAREN, "Expect '(' after function name.");

  // handle functon params
  if (!check(TOKEN_RIGHT_PAREN)) {
    do {
      current->function->arity++;
      if (current->function->arity > 255) {
        errorAtCurrent("Can't have more than 255 parameters.");
      }
      uint8_t constant = parseVariable("Expect parameter name.");
      defineVariable(constant);
    } while (match(TOKEN_COMMA));
  }

  consume(TOKEN_RIGHT_PAREN, "Expect ')' after parameters.");
  consume(TOKEN_LEFT_BRACE, "Expect '{' before function body.");

  // compile block body
  // as we do that, all of the functions that emit bytecode write to the chunk owned by the new Compiler's function
  block();

  // no `endScope()` call here because Compiler is ended completely when the end of a function body is reached
  // no need to close the lingering outermost scope
  // store the compiled function object in the surrounding function's constant table
  ObjFunction* function = endCompiler();

  // create a new closure to wrap a function at the end of function declaration
  emitBytes(OP_CLOSURE, makeConstant(OBJ_VAL(function)));

  // OP_CLOSURE has variably-sized encoding, two one-byte operands per upvalue captured by the closure
  // - `isLocal` - for telling if the captured value is a local variable or a closure
  // - `index` - local slot or upvalue index to capture
  for (int i = 0; i < function->upvalueCount; i++) {
    emitByte(compiler.upvalues[i].isLocal ? 1 : 0);
    emitByte(compiler.upvalues[i].index);
  }
}

static void method() {
  // adds the method name token’s lexeme to the constant table, getting back a table index
  consume(TOKEN_IDENTIFIER, "Expect method name.");
  uint8_t constant = identifierConstant(&parser.previous);

  // compile the subsequent parameter list and function body
  // then, emit code to create an ObjClosure and leave it on the top of the stack for the vm to find at runtime
  FunctionType type = TYPE_METHOD;

  // check to see of hte method that we are compiling is `init`
  if (parser.previous.length == 4 && memcmp(parser.previous.start, "init", 4) == 0) {
    type = TYPE_INITIALIZER;
  }

  function(type);

  emitBytes(OP_METHOD, constant);
}

// class declaration parsing
static void classDeclaration() {
  // name of the class - comes after the `class` keyword
  consume(TOKEN_IDENTIFIER, "Expect class name.");

  // keep this so we can find the methods associated with this classname
  // this will be loaded back on the top of the stack
  Token className = parser.previous;

  // class name needs to remain somewhere the runtime can find it in order to do stuff like print the class name
  uint8_t nameConstant = identifierConstant(&parser.previous);
  declareVariable();

  // push a new ClassCompiler onto the implicitly-linked stack to indicate the new innermost current class
  ClassCompiler classCompiler;
  classCompiler.enclosing = currentClass;
  currentClass = &classCompiler;

  // instruction create the class at runtime
  emitBytes(OP_CLASS, nameConstant);

  // define the variable for the class's name
  // allows users to refer to the containing class in its own methods
  defineVariable(nameConstant);

  // add the variable with the classname to the top of the stack
  namedVariable(className, false);

  // compile the body - empty for now
  consume(TOKEN_LEFT_BRACE, "Expect '{' before class body.");

  // lox doesn't have field declarations, so anything before hte closing brace at the end of the class body must be
  //    a method
  // stop compiling methods when we hit the final curly or EOF
  while (!check(TOKEN_RIGHT_BRACE) && !check(TOKEN_EOF)) {
    method();
  }

  consume(TOKEN_RIGHT_BRACE, "Expect '}' after class body.");

  // once we get thru all the methods, we no longer need the class
  emitByte(OP_POP);

  // pop the current innermost stack off of the stack as we are done compiling it
  currentClass = currentClass->enclosing;
}

// functions are first class values - a function declaration stores one on a newly-declared var
// parse the name like any other variable declaration
static void funDeclaration() {
  uint8_t global = parseVariable("Expect function name.");

  // in order to allow a function to refer to its own name inside its body, mark the function's declaration
  //    variable initialized as soon as the name is compiled
  markInitialized();

  // compile the rest of the function, parameter list and block body
  function(TYPE_FUNCTION);
  defineVariable(global);
}

static void varDeclaration() {
  uint8_t global = parseVariable("Expect variable name.");

  if (match(TOKEN_EQUAL)) {
    expression();
  } else {
    emitByte(OP_NIL);
  }
  consume(TOKEN_SEMICOLON,
          "Expect ';' after variable declaration.");

  defineVariable(global);
}

static void expressionStatement() {
  expression();
  consume(TOKEN_SEMICOLON, "Expect ';' after expression.");
  emitByte(OP_POP);
}

static void forStatement() {
  beginScope();
  // this doesn't actually do anything - it just looks nice to humans
  consume(TOKEN_LEFT_PAREN, "Expect '(' after 'for'.");

  // allow for no initializer, a variable declaration, or an expression
  if (match(TOKEN_SEMICOLON)) {
    // no initializer.
  } else if (match(TOKEN_VAR)) {
    varDeclaration();
  } else {
    expressionStatement();
  }

  // record bytecode offset after initializer
  int loopStart = currentChunk()->count;

  // condition clause
  int exitJump = -1;
  if (!match(TOKEN_SEMICOLON)) {
    expression();
    consume(TOKEN_SEMICOLON, "Expect ';' after loop condition.");

    // jump out of the loop if the condition is false.
    exitJump = emitJump(OP_JUMP_IF_FALSE);
    emitByte(OP_POP); // condition.
  }

  // increment clause
  if (!match(TOKEN_RIGHT_PAREN)) {
    // compile the increment, but don't execute it until after the body, so hop over it at runtime and then come back
    int bodyJump = emitJump(OP_JUMP);
    int incrementStart = currentChunk()->count;
    expression();
    // discard the value of the resulting increment clause - we only execute it for its side effect
    emitByte(OP_POP);
    consume(TOKEN_RIGHT_PAREN, "Expect ')' after for clauses.");

    //
    emitLoop(loopStart);

    // change loopStart to point where the increment begins
    loopStart = incrementStart;
    patchJump(bodyJump);
  }

  statement();
  emitLoop(loopStart);

  // patch jump only when there is no condition clause
  if (exitJump != -1) {
    patchJump(exitJump);
    emitByte(OP_POP); // Condition.
  }
  endScope();
}

static void ifStatement() {
  // this doesn't actually do anything - it just looks nice to humans
  consume(TOKEN_LEFT_PAREN, "Expect '(' after 'if'.");
  // compile the condition - left at the top of the stack during runtime
  expression();
  consume(TOKEN_RIGHT_PAREN, "Expect ')' after condition.");

  // this will say how far to jump ahead in the bytecode if the condition is false
  // do find that, use emitJump to calculate the potential jump offset
  int thenJump = emitJump(OP_JUMP_IF_FALSE);

  // pop off the condition from the stack
  emitByte(OP_POP);

  // look at the condtion
  statement();

  // this will calculate how far is needed to jump over the else branch
  // this jump is always taken if the `then` branch is executed
  int elseJump = emitJump(OP_JUMP);

  patchJump(thenJump);
  emitByte(OP_POP);

  if (match(TOKEN_ELSE)) statement();
  patchJump(elseJump);
}

// compile the rest of the print statement once detected
static void printStatement() {
  expression();
  consume(TOKEN_SEMICOLON, "Expect ';' after value.");
  emitByte(OP_PRINT);
}

static void returnStatement() {
  if (current->type == TYPE_SCRIPT) {
    error("Can't return from top-level code.");
  }

  if (match(TOKEN_SEMICOLON)) {
    // return;
    emitReturn();
  } else {
    if (current->type == TYPE_INITIALIZER) {
      error("Can't return a value from an initializer.");
    }

    // return <some_expression>
    expression();
    consume(TOKEN_SEMICOLON, "Expect ';' after return value.");
    emitByte(OP_RETURN);
  }
}

// handle while loops similar-ish logic to if statements
static void whileStatement() {
  // this will help to track where we need to jump back to in code if the loop body is to be executed more than once
  int loopStart = currentChunk()->count;
  // compile the condition expression
  consume(TOKEN_LEFT_PAREN, "Expect '(' after 'while'.");
  expression();
  consume(TOKEN_RIGHT_PAREN, "Expect ')' after condition.");

  // skip loop body if condition is falsey
  int exitJump = emitJump(OP_JUMP_IF_FALSE);
  emitByte(OP_POP);
  statement();

  emitLoop(loopStart);

  patchJump(exitJump);
  emitByte(OP_POP);
}

// skip tokens indiscriminately until reaching a statement boundary
// find the boundary by looking for a preceding token that can end a statement or look for a subsequent token that
//    starts a statement
static void synchronize() {
  parser.panicMode = false;

  while (parser.current.type != TOKEN_EOF) {
    if (parser.previous.type == TOKEN_SEMICOLON)
      return;
    switch (parser.current.type) {
    case TOKEN_CLASS:
    case TOKEN_FUN:
    case TOKEN_VAR:
    case TOKEN_FOR:
    case TOKEN_IF:
    case TOKEN_WHILE:
    case TOKEN_PRINT:
    case TOKEN_RETURN:
      return;

    default:
      ; // do nothing.
    }

    advance();
  }
}

static void declaration() {
  if (match(TOKEN_CLASS)) {
    classDeclaration();
  } else if (match(TOKEN_FUN)) {
    funDeclaration();
  } else if (match(TOKEN_VAR)) {
    varDeclaration();
  } else {
    statement();
  }

  if (parser.panicMode)
    synchronize();
}

static void statement() {
  if (match(TOKEN_PRINT)) {
    printStatement();
  } else if (match(TOKEN_FOR)) {
    forStatement();
  } else if (match(TOKEN_IF)) {
    ifStatement();
  } else if (match(TOKEN_RETURN)) {
    returnStatement();
  } else if (match(TOKEN_WHILE)) {
    whileStatement();
  } else if (match(TOKEN_LEFT_BRACE)) {
    beginScope();
    block();
    endScope();
  } else {
    expressionStatement();
  }

}

// recursively call into `expression()` to compile the expression between parentheses
static void grouping(bool canAssign) {
  expression();
  // assume that the `(` has already been consumed
  consume(TOKEN_RIGHT_PAREN, "Expect ')' after expression.");
}

// compile number literals
static void number(bool canAssign) {
  // assume token has already been consumed and stored in `previous`
  double value = strtod(parser.previous.start, NULL);
  emitConstant(NUMBER_VAL(value));
}

static void or_(bool canAssign) {
  int elseJump = emitJump(OP_JUMP_IF_FALSE);
  int endJump = emitJump(OP_JUMP);

  patchJump(elseJump);
  emitByte(OP_POP);

  parsePrecedence(PREC_OR);
  patchJump(endJump);
}

static void string(bool canAssign) {
  // this is where any escape character support should go
  // + 1 and - 2 bounds trim the leading and trailing quotes
  emitConstant(OBJ_VAL(copyString(parser.previous.start + 1, parser.previous.length - 2)));
}

static void variable(bool canAssign) {
  namedVariable(parser.previous, canAssign);
}

// treat this as a lexically scoped local variable whose value gets magically initialized
// when this function is called, the `this` token has just been consumed and is stored as the previous token
static void this_(bool canAssign) {
  // chek if we are in a class or not
  if (currentClass == NULL) {
    error("Can't use 'this' outside of a class.");
    return;
  }

  // `this` cannot be assigned to
  variable(false);
}

static void unary(bool canAssign) {
  TokenType operatorType = parser.previous.type;

  // compile operand
  // this allows nested unary expressions like `!!`
  parsePrecedence(PREC_UNARY);

  // emit the operator instruction
  // write the negate instruction after its operand’s bytecode
  //    1. we evaluate the operand first which leaves its value on the stack.
  //    2. then we pop that value, negate it, and push the result.
  switch (operatorType) {
  case TOKEN_BANG: emitByte(OP_NOT); break;
  case TOKEN_MINUS: emitByte(OP_NEGATE); break;
  default: return; // unreachable.
  }
}

ParseRule rules[] = {
  [TOKEN_LEFT_PAREN]    = {grouping, call,   PREC_CALL},
  [TOKEN_RIGHT_PAREN]   = {NULL,     NULL,   PREC_NONE},
  [TOKEN_LEFT_BRACE]    = {NULL,     NULL,   PREC_NONE},
  [TOKEN_RIGHT_BRACE]   = {NULL,     NULL,   PREC_NONE},
  [TOKEN_COMMA]         = {NULL,     NULL,   PREC_NONE},
  [TOKEN_DOT]           = {NULL,     dot,    PREC_CALL},
  [TOKEN_MINUS]         = {unary,    binary, PREC_TERM},
  [TOKEN_PLUS]          = {NULL,     binary, PREC_TERM},
  [TOKEN_SEMICOLON]     = {NULL,     NULL,   PREC_NONE},
  [TOKEN_SLASH]         = {NULL,     binary, PREC_FACTOR},
  [TOKEN_STAR]          = {NULL,     binary, PREC_FACTOR},
  [TOKEN_BANG]          = {unary,    NULL,   PREC_NONE},
  [TOKEN_BANG_EQUAL]    = {NULL,     binary, PREC_NONE},
  [TOKEN_EQUAL]         = {NULL,     NULL,   PREC_NONE},
  [TOKEN_EQUAL_EQUAL]   = {NULL,     binary, PREC_NONE},
  [TOKEN_GREATER]       = {NULL,     binary, PREC_NONE},
  [TOKEN_GREATER_EQUAL] = {NULL,     binary, PREC_NONE},
  [TOKEN_LESS]          = {NULL,     binary, PREC_NONE},
  [TOKEN_LESS_EQUAL]    = {NULL,     binary, PREC_NONE},
  [TOKEN_IDENTIFIER]    = {variable, NULL,   PREC_NONE},
  [TOKEN_STRING]        = {string,   NULL,   PREC_NONE},
  [TOKEN_NUMBER]        = {number,   NULL,   PREC_NONE},
  [TOKEN_AND]           = {NULL,     and_,   PREC_AND},
  [TOKEN_CLASS]         = {NULL,     NULL,   PREC_NONE},
  [TOKEN_ELSE]          = {NULL,     NULL,   PREC_NONE},
  [TOKEN_FALSE]         = {literal,  NULL,   PREC_NONE},
  [TOKEN_FOR]           = {NULL,     NULL,   PREC_NONE},
  [TOKEN_FUN]           = {NULL,     NULL,   PREC_NONE},
  [TOKEN_IF]            = {NULL,     NULL,   PREC_NONE},
  [TOKEN_NIL]           = {literal,  NULL,   PREC_NONE},
  [TOKEN_OR]            = {NULL,     NULL,   PREC_OR},
  [TOKEN_PRINT]         = {NULL,     NULL,   PREC_NONE},
  [TOKEN_RETURN]        = {NULL,     NULL,   PREC_NONE},
  [TOKEN_SUPER]         = {NULL,     NULL,   PREC_NONE},
  [TOKEN_THIS]          = {this_,    NULL,   PREC_NONE},
  [TOKEN_TRUE]          = {literal,  NULL,   PREC_NONE},
  [TOKEN_VAR]           = {NULL,     NULL,   PREC_NONE},
  [TOKEN_WHILE]         = {NULL,     NULL,   PREC_NONE},
  [TOKEN_ERROR]         = {NULL,     NULL,   PREC_NONE},
  [TOKEN_EOF]           = {NULL,     NULL,   PREC_NONE},
};

ObjFunction* compile(const char* source) {
  initScanner(source);

  Compiler compiler;
  initCompiler(&compiler, TYPE_SCRIPT);

  parser.hadError = false;
  parser.panicMode = false;

  advance();

  // compile declarations until we hit the end of a source file
  while (!match(TOKEN_EOF)) {
    declaration();
  }

  ObjFunction* function = endCompiler();
  return parser.hadError ? NULL : function;
}

// mark the values that it holds
// walk the whole list since declarations can nest
void markCompilerRoots() {
  Compiler* compiler = current;
  while (compiler != NULL) {
    markObject((Obj*)compiler->function);
    compiler = compiler->enclosing;
  }
}
