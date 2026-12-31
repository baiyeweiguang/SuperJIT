/* Keep primitive types and all array representations with the basic VM.
   Group optional syntax, dynamic dispatch and snapshots separately. These
   placement hints never remove a feature or change segment permissions. */
SECTIONS {
 .sj_optional : {
   /* Keep diagnostic paths out of the startup cluster. */
   *engine.o(.text.*encode_issue* .text.*Engine5stats* .text.*Engine12append_stats*)
   *vm.o(.text.*Runtime12append_stats* .text.*append_counter*)
   *builtins.o(.text.*describe_tools*)
   *functions.o(.text.*construct* .text.*member_call* .text.*function_value* .text.*call_value* .text.*apply*)
   *compiler.o(.text.*Parser8external* .text.*Parser17class_declaration*
               .text.*Parser5ctype* .text.*Parser6unpack*
               .text.*Parser13parallel_loop* .text.*Parser7imports*
               .text.*Parser8for_each* .text.*Parser9unpack_at*
               .text.*Parser8for_loop* .text.*Parser7capture*
               .text.*Parser8try_stmt* .text.*Parser11type_params* .text.*Lexer5regex*)
   *heap.o(.text.*4Heap*clone*
           .text.*4Heap*4keys* .text.*4Heap*8snapshot* .text.*4Heap*12borrow_bytes*
           .text.*4Heap*6resize* .text.*4Heap*6remove*)
 }
} INSERT AFTER .text;
