//
// UINT64 R8sHvc (UINT64 Function, UINT64 A1, UINT64 A2, UINT64 A3, UINT64 A4)
// One HVC to Samsung's hypervisor (H-Arx stays at EL2 even with uh erased). Arguments in x0-x4
// as the call wants them, result in x0.
//
#include <AsmMacroLib.h>

ASM_FUNC(R8sHvc)
  dsb   sy
  hvc   #0
  dsb   sy
  ret
