# C-- (cmm) — Language Reference

cmm is a small, statically-checked language that compiles to portable C99 and
then to a native executable. This document covers the language itself; see the
library docs (linked from [README.md](README.md)) for the standard library and
built-in namespaces.

## A complete program

```
// hello.cmm
class Hello;
use Out;

fn main() {
    Out.line("Hello, world!");
}
```

```
cmm run hello.cmm           # compile + run
cmm build hello.cmm -o hi   # compile to a native binary
```

Every program has one entry class containing `fn main()`. Execution constructs
the entry class and calls its `main`.

## Files and classes

- **One class per file.** A source file begins with `class Name;` and the file
  name must match the class (`Bank` lives in `Bank.cmm`).
- Other classes are pulled in with `use OtherClass;` or `use "<path>";`. See
  [Imports](#imports) below for exactly where each form looks.
- A class is a namespace of fields and functions. There is no inheritance.

```
class Bank;

@balance: Int;        // class variable (state), see below

fn deposit(amount: Int) {
    @balance = (@balance + amount);
}
```

## Imports

Two forms of `use`, resolved relative to the file the `use` statement is in
(not the entry file — a library's own imports resolve relative to the
library, however the program that pulled it in reached it):

- **`use Name;`** — bare class name. Checked, in order:
  1. `Name.cmm` next to this file
  2. `Name/Name.cmm` next to this file (a folder named after the class,
     containing its file)
  3. `libs/Name/Name.cmm` next to this file (a project-local vendored-libs
     convention)
  4. each directory on `$CMMC_PATH` (an escape hatch for unusual layouts —
     not needed for the common cases above)
  5. the compiler's bundled `stdlib/`
- **`use "<path>";`** — an explicit relative path, when the class isn't next
  to this file (or in its `libs/`) and you don't want to reach for
  `CMMC_PATH`. The path's own last segment is the class name. Checked:
  1. `<path>.cmm` (the path points at the class file directly, e.g.
     `use "../cmm-totp/Totp";` → `../cmm-totp/Totp.cmm`)
  2. `<path>/<lastSegment>.cmm` (the path points at a folder named after the
     class, e.g. `use "../Totp";` → `../Totp/Totp.cmm`)
- **`use "https://...";`** — a remote import. Currently parsed and reported
  (`cmmc build -v` prints every one it finds) but not fetched; the referenced
  class must also be reachable through one of the forms above.

There is no relative-path syntax without quotes — `use ../Totp;` is a parse
error, since `.`/`..`/`/` are otherwise operators. Quote it: `use "../Totp";`.

## Comments

```
// line comment
/* block
   comment */
```

## Types

| Type | Notes |
|------|-------|
| `Int` | 64-bit signed integer |
| `Float` | double-precision float |
| `Bool` | `true` / `false` |
| `String` | immutable UTF-8 text |
| `List[T]` | growable ordered list |
| `Dict[V]` | string-keyed map |
| `Data` | dynamic value — any of the above; what JSON decodes into |
| `Void` | no value (procedures) |
| `Socket` | a TCP socket handle |
| `T?` | `T`, or absent — see [Optional types](#optional-types-t) below |

The type system is **lenient**: a `List[Int]` is accepted where a `List[Data]`
is expected, and values carry a runtime tag, so `Data` flows freely. Function
signatures are checked for arity and broad compatibility, not strict generics.

## Optional types (`T?`)

`T?` means "may be absent" — allowed anywhere a type is allowed: params,
returns, fields, locals. There are exactly two ways to unwrap one, and no way
to read a `T?` without going through one of them.

**Bail** — the common case, stays flat:

```
let conn = Mysql.connect(host, port, user, pass, db) else {
    Console.println("could not connect");
    return 1;
}
// conn is Int (not Int?) from here down
```

The `else` block runs exactly when the value is absent, and it must not fall
through — it has to `return` (directly, or via an `if`/`else` where both
branches return), since there's no value to bind if it reaches the end.

**Continue either way** — test presence, keep going in both branches:

```
if (let row = Arr.first(rows)) {
    Console.println(row.getStr("name"));
} else {
    Console.println("no rows");
}
```

The unwrapped name (`row` above) is only in scope inside the `then` block —
the `else` branch never sees it. The same form works on a `while` condition
(`while (let line = ...) { ... }`) for the traversal case; there's no
separate loop construct.

Once unwrapped, the name has the bare type (`T`) for the rest of its scope —
every read of a value that's still `T?` (a binary operand, a method call
receiver, an index, a function argument for a non-optional parameter, a
`return` where the function's declared type is non-optional, ...) is a
compile error telling you to unwrap it first.

**`empty(x)` is unrelated.** `empty(x)` asks "is this container/value falsy —
zero, `""`, an empty list — right now?"; it has nothing to do with `T?` and
in fact rejects a `T?` argument, specifically so the two ideas can't blur back
into the sentinel style this feature replaces. Test presence with `let` or
`if (let ...)`, not `empty()`.

### Definite assignment for bare locals

A **bare** (non-optional) local declared without a value —

```
n: Int;
```

— must be assigned on every path before it's read; reading it first is a
compile error. This only applies to locals (not `@class` fields, which have
no constructor to check it against and keep today's auto-initialized
behavior). It also doesn't apply to `List[T]`/`Dict[V]` declared this way —
an empty container is a real, unambiguous value, not a stand-in for "unset",
so `xs: List[Int];` followed immediately by `xs.add(...)` in a loop works
exactly as before. A nullable declaration (`n: Int?;`) needs no such tracking
either — "not yet set" and "not there" are the same value for a `T?`.

## Values and variables

Assignment both declares and updates a local:

```
x = 10;            // declare
x = (x + 1);       // update
name = "Ada";
ok = true;
ratio = 3.14;
```

`empty` is the absent value (JSON `null`); reading a missing dict key or list
index yields `empty`. Test it with `==`:

```
v = doc.get("missing");
gone = (v == empty);
```

### Class variables

Declared at class scope with `@name: Type;` and referenced with `@name`:

```
@count: Int;

fn tick() {
    @count++;
}
```

## Operators

Arithmetic `+ - * / %`, comparison `== != < <= > >=`, logical `and or not`.
String concatenation uses `+`; if either side is non-string it is stringified.
`==` works on any two values.

`and` / `or` short-circuit: the right operand is not evaluated when the left already
decides, so `(i < xs.length()) and (xs.get(i) == 1)` is a safe bounds guard.

**One operator per expression.** Compound expressions must be parenthesised so
precedence is always explicit:

```
y = (a + (b * c));     // ok
y = a + b * c;         // rejected
```

Unary: negative literals (`-1`) are fine; `not` negates a Bool. Increment and
decrement statements exist: `i++;` and `i--;` (they are statements, not
expressions, and require a variable).

## Control flow

```
if (x > 0) {
    Out.line("positive");
} else {
    Out.line("non-positive");
}

while (i < 10) {
    i++;
}

for item in items {        // iterate a List
    Out.line(item);
}
```

## Functions

```
fn add(a: Int, b: Int) -> Int {
    s = (a + b);
    return s;
}
```

- The return type is written after `->`; omit it for `Void`.
- **`return` accepts any expression** (`return a + b;`, `return foo(x);`,
  `return items.get(0);`) as well as a bare variable. The compiler captures the
  value into a temporary before leaving the frame, so returning an expression is
  exactly equivalent to assigning it to a local and returning that local.
- Call sibling functions directly (`deposit(1)`), other classes through the
  class name, and pass nested calls as arguments. There is **no method
  chaining** — bind intermediate results to variables.

## Magic constants

`__FILE__` and `__DIR__` expand at compile time to the source file's path and
its directory (the path as resolved by the compiler, typically absolute):

```
cfg = __DIR__;     // directory containing this .cmm file
self = __FILE__;   // full path of this .cmm file
```

## Concurrency

`run` starts a call on its own thread and returns a `Job`; `wait` blocks for the
result. `use <lock> { ... }` takes a lock for the block; returning from inside a
`use` block releases the lock automatically.

```
fn main() {
    j1 = run work();
    j2 = run work();
    a = wait j1;
    b = wait j2;
}

fn bump() {
    use @balance {
        @balance = (@balance + 1);
    }   // lock released here, or on early return
}
```

See [concurrency](builtin-concurrency.md) for details.

## Memory

Each function call runs in its own arena (region). Allocations made during the
call are reclaimed when it returns, except the value it returns, which is
relocated to the caller. This keeps steady-state memory low without a garbage
collector — a loop that allocates gigabytes cumulatively stays at a few MB
resident.

## Reserved words

`class use fn if else for in while return run wait empty native and or not true
false`. These cannot be used as identifiers or method names (this is why, e.g.,
the shell escape is `Sys.exec`, not `Sys.run`).

## Current limitations

- No first-class functions / lambdas, so `map` / `filter` / `reduce` are not
  provided yet.
- No inheritance or interfaces.
- One operator per expression (parenthesise compound math).
- TLS is certificate-verified against a bundled CA store (vendored mbedTLS).
- Call your own class's functions unqualified (`foo()`), not qualified
  (`ClassName.foo()`). `ClassName.method()` always constructs a fresh instance
  of `ClassName` — correct for calling a *different* file's class statically,
  but if `ClassName` is your own class, that fresh instance's class variables
  are independent of the caller's, so a `use @var { @var = ...; }` write
  inside the callee won't be visible to the caller afterward. Every shipped
  example (`Bank.cmm`, `DevServer.cmm`, `Acme.cmm`) calls its own functions
  unqualified for exactly this reason.
