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
and `-l` arguments go to the linker. Error messages are in Venetian.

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
| `strutura` | `struct` | | `foresto` | `extern` (a C function) |
| `vero` / `falso` | `true` / `false` | | `grandesa` | `sizeof` |
| `gnente` | `NULL` | | `prinsipal` | `main` |

Accents are optional (`seno`, `finche`, `xe`). Built-in functions: `scrivi`
(printf), `lexi` (scanf), `ciapa` (malloc), `mola` (free), `longhesa` (strlen),
`raixa` (sqrt), `va_fora` (exit). Any other C function can be declared:

```c
foresto dopio pow(dopio a, dopio b);
```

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

Not there yet: preprocessor and includes, `typedef`, `enum`, `union`, unsigned
types, `float`, function pointers, `goto`, the comma operator, `static`/`const`,
and debug information. Array lengths must be literal numbers. Structures can be
passed by value between xè functions, but only by pointer to `foresto` ones.

As in C, array bounds and pointers are not checked.

## How it works

`Lexer.cpp` → tokens → `Parser.cpp` → AST (`Ast.h`) → `CodeGen.cpp`, which checks
types and emits LLVM IR → `main.cpp`, which optimises and then writes a file,
links, or runs the program through LLVM's JIT.

`tests/ok` and `examples` must print exactly their `.out` file at `-O0`, `-O2` and
under `--run`. `tests/bad` must be rejected at the line, and with the message,
given in the first line.

## Licence

MIT, see [LICENSE](LICENSE).
