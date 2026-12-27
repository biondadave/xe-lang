# xè

A small C-like language with Venetian words, and `xec`, its compiler, written in
C++20 on top of LLVM. *Xè* means "is", and it is the assignment operator:

```c
intiero fatorial(intiero n) {
    se (n < 2) torna 1;
    torna n * fatorial(n - 1);
}

intiero prinsipal() {
    intiero x xè 5;
    scrivi("El fatorial de %d el xè %d\n", x, fatorial(x));
    torna 0;
}
```

## Build

Needs CMake, a C++20 compiler and the LLVM 21 development files. `cc` is used to
link the programs you compile.

```bash
sudo apt install llvm-21-dev      # Ubuntu 26.04
cmake -S . -B build && cmake --build build -j
ctest --test-dir build -j8
```

## Use

```bash
build/xec examples/ciao.xe -o ciao && ./ciao   # compile to a native program
build/xec --run examples/vita.xe               # compile in memory and run
build/xec --ir examples/ciao.xe                # LLVM IR; -S assembly, -c object
```

`-O0` to `-O3` choose the optimisation level (default `-O2`). `.o`, `.a`, `.so`
and `-l` arguments go to the linker. `-I DIR` and `-D NAME=VALUE` are for the
preprocessor. With `-g` (best with `-O0`) the program can be followed in gdb, line
by line and with its variables. Error messages are in Venetian.

## Words

| xè | C | | xè | C |
|---|---|---|---|---|
| `xè` or `=` | `=` | | `se` / `senò` | `if` / `else` |
| `intiero` | `int` (32 bit) | | `finché` | `while` |
| `longo` | `long` (64 bit) | | `fa` ... `finché` | `do` ... `while` |
| `caràtere` | `char` (signed) | | `par` | `for` |
| `dopio` | `double` | | `sielgi` / `caxo` / `altro` | `switch` / `case` / `default` |
| `lògico` | `bool` | | `ronpi` / `vanti` | `break` / `continue` |
| `vodo` | `void` | | `torna` | `return` |
| `strutura` | `struct` | | `foresto` | `extern` |
| `vero` / `falso` | `true` / `false` | | `grandesa` | `sizeof` |
| `gnente` | `NULL` | | `prinsipal` | `main` |
| `galegiante` | `float` | | `ciama` | `typedef` |
| `positivo` | `unsigned` | | `elenco` | `enum` |
| `union` | `union` | | `curto` | `short` (16 bit) |
| `fiso` | `const` | | `statico` | `static` |
| `salta` | `goto` | | | |

`positivo` goes on either side of the type (`intiero positivo`, `positivo longo`),
and alone it means `intiero positivo`. Zero is included, whatever the word says.

Accents are optional (`seno`, `finche`, `xe`). Built-in functions: `scrivi`
(printf), `lexi` (scanf), `ciapa` (malloc), `mola` (free), `longhesa` (strlen),
`raixa` (sqrt), `va_fora` (exit). Any other C function can be declared:

```c
foresto dopio pow(dopio a, dopio b);
```

Declarations read as in C, including pointers to functions:

```c
ciama elenco { SERCIO, QUADRATO } Tipo;
ciama strutura {
    Tipo tipo;
    union { galegiante ragio, lato; };      // anonymous members work
} Forma;

intiero (*f)(intiero, intiero) xè soma;     // f(2, 3) or (*f)(2, 3)
dopio (*tabela[2])(dopio) xè {sin, cos};    // an array of them
ciama intiero (*Confronto)(vodo *, vodo *); // a name for the type
```

See `examples/forme.xe` for all of these together. Bit fields, designated
initialisers (`{.x xè 1, [3] xè 5}`), compound literals (`(Ponto){1, 2}`),
labels and the comma operator are written as in C.

Structures are laid out and passed as C does, so xè and C files can call each
other and share variables (`foresto intiero x;`). On anything but x86-64 Linux
and macOS, `foresto` functions only take structures by pointer.

## Preprocessor

| xè | C | | xè | C |
|---|---|---|---|---|
| `#includi "file.xe"` | `#include` | | `#se`, `#senò_se`, `#senò` | `#if`, `#elif`, `#else` |
| `#definisi` / `#desfa` | `#define` / `#undef` | | `#fin` | `#endif` |
| `#una_volta` | `#pragma once` | | `#se_definìo`, `#se_no_definìo` | `#ifdef`, `#ifndef` |
| `#eròr` | `#error` | | `definìo(X)` | `defined(X)` |

Macros take arguments, `#`, `##` and `...` (as `__ARGOMENTI__`). `__LINEA__`,
`__FILE__` and `__XE__` are defined. Included files are looked for next to the
current one and then in the `-I` directories; `<file>` looks only in the latter.
They have to be xè files: C headers cannot be read, so declare what you need.

Venetian has no single official spelling. To change or add words, edit the table
at the top of `src/Lexer.cpp`; the built-in functions are in `CodeGen::builtin`.

## Differences from C

Safer or simpler:

- Local variables start from zero.
- Functions can be used before they are defined, without a prototype.
- Integer overflow wraps, shift amounts are taken modulo the width, and
  converting a `dopio` that does not fit saturates.
- Different pointer types need a cast (except to and from `vodo*`), and a
  function that can end without `torna` is an error.
- `grandesa` gives a `longo`, and `lògico` is a real type.

Not there: xè functions with a variable number of arguments (only `foresto` ones
can have them), arrays whose length is known at run time, `volatile`, `inline`,
`long double`, `_Generic`, and reading C headers. A bit field narrower than 32
bits is read as an `intiero`, as in C.

As in C, jumping over a declaration with `salta` or into a `sielgi` leaves that
variable without a value.

As in C, array bounds and pointers are not checked.

## How it works

`Lexer.cpp` → `Preprocessor.cpp` → tokens → `Parser.cpp` → AST (`Ast.h`, with the
types in `Types.cpp`) → `CodeGen.cpp`, which checks types and emits LLVM IR, with
`Debug.cpp` describing it to debuggers → `main.cpp`, which optimises and then
writes a file, links, or runs the program through LLVM's JIT.

`tests/ok` and `examples` must print exactly their `.out` file at `-O0` and `-O2`,
with and without `-g`, and under `--run`. `tests/bad` must be rejected at the line, and with the message,
given in the first line.

## Licence

MIT, see [LICENSE](LICENSE).
