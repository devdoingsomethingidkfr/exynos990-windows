# Side keys and battery

Two drivers, both untested on hardware, both the same on all six S20 phones.

## Side keys (`r8skeys`, `ACPI\RWOA0006`)

| Key | Pin | In Windows |
|---|---|---|
| Volume up | gpa0-3 | volume up (shows the volume flyout) |
| Volume down | gpa0-4 | volume down |
| Power | gpa2-4 | Windows key (opens Start) |
| Power + volume down | | Ctrl+Alt+Del |

The pins are polled every 20 ms (no interrupt). To stop the power key from acting
as the Windows key, set `PowerKey` = 0 (DWORD) under the device's
`Device Parameters` key and restart the device.

Checking it: Device Manager > Human Interface Devices > "Galaxy S20 side keys".
Its `Device Parameters` key counts presses (`Presses`, `LastKeys`: bit 0 up, 1 down, 2 power)
and records the pin functions it found (`Con`).

## Battery (`r8sbatt`, `ACPI\RWOA0007`)

Reads the MAX77705 fuel gauge (0x36) and charger (0x69) over the HSI2C_7 pins
(gpp1-6/7), bit-banged because Windows has no driver for Samsung's I2C controller.
For the battery it only reads; charging is whatever the MAX77705 does on its own.

The same driver also runs the USB-C port's power role (it's the same chip): every
500 ms it reads the USB-C controller's CC state. An OTG device (we are the power
source) gets the 5 V boost and the D+/D- switch routed to the USB PHY; a charger,
a PC or nothing gets buck + charging and no boost. `CcStat` (0 none, 1 charger/PC,
2 OTG device), `ChargerMode` and `OtgOn` in `Device Parameters` show what it did, and
`Usb*` the USB controller's registers at the last OTG attach.

Windows gets: percentage (the gauge's own RepSOC), plugged in / charging, voltage,
discharge rate, time left, cycle count, temperature.

Checking it: Device Manager > Batteries > "Galaxy S20 battery (MAX77705)". Its
`Device Parameters` key has `Found` (0 = the fuel gauge did not answer, otherwise
the GPIO used as SCL), `Percent`, `mV`, `mA`, `Online`.

Capacity in mAh needs the sense resistor, which Samsung's driver calls
`fg_resistor`: 2 on the S20 FE / S20 / S20+, 5 on the S20 Ultra. The driver guesses
from the gauge's DesignCap register; set `FgResistor` (DWORD) to force it. The
percentage does not depend on it.
