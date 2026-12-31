/* Keep the CLI and dispatcher constants adjacent to the ELF metadata.
    Preserve native segment permissions, RELRO and the default unwind tables. */
SECTIONS {
 .sj_const : {
   *native_loop.o(.rodata*)
   *os.o(.rodata*) *tasks.o(.rodata*) *net.o(.rodata*) *functions.o(.rodata*)
   *zygote.o(.rodata*) *heap.o(.rodata*) *main.o(.rodata*) *engine.o(.rodata*) *imports.o(.rodata*)
   *compiler.o(.rodata*) *vm.o(.rodata*) *builtins.o(.rodata*) *numeric.o(.rodata*)
   *floating_from_chars.o(.rodata*)
   *floating_to_chars.o(.rodata.*DOUBLE_POW5* .rodata.*FLOAT_POW5*)
   *jit.o(.rodata*) *numbers.o(.rodata*)
   *(.rodata*prime_list* .rodata*Prime_rehash_policy* .rodata.cst* .rodata.*.str1.* .rodata.str1.*)
 }
} INSERT BEFORE .init;
