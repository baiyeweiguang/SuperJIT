/* GNU ld only. Group IPC, allocator and JSON paths before the frontend and VM.
    Unmatched symbols, optional tools and exception paths retain the default
    layout. Symbol patterns are hints only and never discard functions. */
SECTIONS {
 .fini : { KEEP (*(SORT_NONE(.fini))) }
 .sj_host : {
  *crt*.o(.text)
  *system_error.o(.text*) *memory_resource.o(.text*)
  *(.text.__cxa_guard* .text._ZSt11_Hash_bytes* .text._ZNKSt8__detail20_Prime_rehash_policy* .text.*constant_init*)
  *(.text._Znw* .text._Zna* .text._Zda* .text._Zdl* .text._ZSt*Rb_tree* .text._ZNSt6chrono* .text._ZSt*handler* .text._ZNSt3pmr* .text._ZNKSt3pmr*)
  *(.text._ZNSt7__cxx1112basic_string* .text._ZNKSt7__cxx1112basic_string* .text._ZNKSt17basic_string_view* .text._ZNSt17basic_string_view*)
  *zygote.o(.text .text._Z*)
  *heap.o(.text._ZN2sj10JsonParser* .text._ZN2sj10json_parse* .text._ZN2sj10valid_utf8* .text._ZN2sj4Heap[CD]* .text._ZNK2sj4Heap* .text._ZN2sj4Heap7Storage*)
  *engine.o(.text._ZNK2sj6Engine5stats* .text._ZN2sj5quote*)
 }
 .sj_program : {
  *(.text.startup* .text._ZN2sj9RegionJit[CD]* .text.*9RegionJit5State*)
  *main.o(.text .text._Z*)
  *imports.o(.text .text._Z*)
  *engine.o(.text .text._Z*)
  *heap.o(.text .text._Z*)
  *compiler.o(.text .text._Z*)
  *vm.o(.text .text._Z*)
  *builtins.o(.text .text._Z*)
  *numeric.o(.text .text._Z*)
  *functions.o(.text .text._Z*)
  /* Keep both native backends adjacent, separate from startup and IPC. */
  *jit.o(.text .text._Z*)
  *native_loop.o(.text .text._Z*)
  *tasks.o(.text.*validate_task* .text.*task_specs* .text.*task_tick* .text.*task_roots*)
  *extras.o(.text.*validate_extra* .text.*extra_specs*)
  *os.o(.text .text._Z*)
  *numbers.o(.text .text._Z*)
  *net.o(.text .text._Z*)
  *tasks.o(.text.*task_builtin* .text.*socket_closed* .text.*cooperative_poll* .text.*Network*)
  *extras.o(.text .text._Z*)
  /* Group the decimal conversion routines used by the CLI when linking
     libstdc++ statically. Other standard libraries use their own layout. */
  *floating_from_chars.o(.text .text.*from_chars*double* .text.*from_chars*Rd* .text._Z*fast_float*)
  *floating_to_chars.o(.text .text.*to_chars*PcS_d* .text.*to_chars*Id* .text.*ryu* .text.*special_value*Id*)
 }
} INSERT BEFORE .text;
