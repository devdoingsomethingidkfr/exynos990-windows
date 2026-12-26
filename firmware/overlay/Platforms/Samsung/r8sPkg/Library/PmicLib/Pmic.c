/** @file
  r8s-woa: PMICs PmicDxe sets up on the S20 FE.

  Mu-Silicium's S5E9830 list (from x1s) also has three HSI2C PMICs: S2DOS05 (bus 4, 0x60),
  S2MPB02 (bus 27) and S2MPB03 (bus 38). On the S20 FE the S2DOS05 write timed out three
  times ("failed to probe s2dos05 on bus 4", DEBUG build, 2026-12-26) and the rest of the
  list cost long timeouts too: boot took minutes. Only the SPEEDY PMICs stay; those go
  through ACPM (R8sAcpmSpeedyDxe).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Library/PmicLib.h>

STATIC
EFI_PMIC_DATA
gPmicData = {
  {
    {
      .Id        = ID_S2MPS19,
      .BusNumber = 0
    },
    {
      .Id        = ID_S2MPS22,
      .BusNumber = 1
    }
  },
  {
    { 0 }                       // no HSI2C PMICs (InitHsI2cPmics stops at an Id of 0)
  }
};

EFI_PMIC_DATA*
GetPmicData ()
{
  return &gPmicData;
}
