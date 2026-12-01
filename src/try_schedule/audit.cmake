cmake_minimum_required(VERSION 4.4)

set(start_symbol _ZN10sched_flow9execution6detail25signal_schedule_operation5startEv)
execute_process(
  COMMAND "${objdump}" -dr --insn-width=16 "--disassemble=${start_symbol}" "${artifact}"
  OUTPUT_VARIABLE disassembly COMMAND_ERROR_IS_FATAL ANY
)
string(REGEX MATCHALL "\n[ \t]*[0-9a-f]+:\t([0-9a-f][0-9a-f] )+[ \t]*\t" instructions "${disassembly}")
string(REGEX REPLACE "\n[ \t]*[0-9a-f]+:\t" "" code "${instructions}")
string(REGEX REPLACE "[; \t]" "" code "${code}")

# Exact audited SysV x86-64 bodies. Both have only forward branches, one byte
# exchange for try admission, one byte store for receiver completion, and ret.
# Reject helper calls, instrumentation, new code generation and relocations.
set(gcc_code 488b074885c0740831d2861084d27410488b4708c60001c30f1f840000000000488b4708c60002c3)
set(clang_code 488b074885c0741231c9860880e101b00228c8488b4f088801c3b001488b4f088801c3)
if(NOT disassembly MATCHES "file format elf64-x86-64" OR disassembly MATCHES "R_X86_64_"
   OR (NOT code STREQUAL gcc_code AND NOT code STREQUAL clang_code))
  message(FATAL_ERROR "TRY-SCHEDULE: unrecognized signal start code in ${artifact}\n${disassembly}")
endif()

if(audit_handler)
  execute_process(
    COMMAND "${objdump}" -d --no-show-raw-insn
      --disassemble=sched_flow_test_signal_handler "${artifact}"
    OUTPUT_VARIABLE disassembly COMMAND_ERROR_IS_FATAL ANY
  )
  string(REGEX MATCHALL "\n[ \t]*[0-9a-f]+:[ \t]+[^\n]+" instructions "${disassembly}")
  list(LENGTH instructions instruction_count)
  if(NOT instruction_count EQUAL 2
     OR NOT instructions MATCHES "mov[ \t]+0x[0-9a-f]+\\(%rip\\),%rdi[ \t]+#[^\n]+pending"
     OR NOT instructions MATCHES "jmp[ \t]+[0-9a-f]+ <${start_symbol}>")
    message(FATAL_ERROR "TRY-SCHEDULE: unsafe fixture entry in ${artifact}\n${disassembly}")
  endif()
endif()
