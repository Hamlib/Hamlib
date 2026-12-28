# HAMLIB 5.0 - Release Notes (DRAFT)                           2026-12-01(target)

*Work in progress - features TBD*

This major release includes a restructuring of HAMLIB internal storage, forcing
changes to the Application Binary Interface(ABI).

## New Hardware
- TBD

## Bug fixes & code cleanups
- shortfreq_t changed to int32? (may not happen)
- Functions rig_get_conf(), rot_get_conf() and amp_get_conf() have been removed.
  See [issue #924](https://github.com/Hamlib/Hamlib/issues/924).
- Clean up bandwidth handling in newcat.c.  Move data from code to priv_caps.
- Convert ncboolean (in newcat.h) to real `bool` typedef. Clean up previous
  pseudo-boolean code.

## Build changes
- C compiler needs at least c11 capability.

## Application changes

### IC-9700 and IC-9700NET

- Direct connections keep Main and Sub A/B registers separate. Ordinary
  split writes follow the unselected Main register. Establish Main split
  before switching to Sub. Explicit memory writes are refused
  when Hamlib cannot verify the destination.
- Ordinary `rig_set_split_mode()`, `rig_set_split_freq_mode()` and
  `otherVFO` mode writes reject programmable DSP widths with
  `-RIG_ENAVAIL` before writing. Use a filter preset (1–3), the default
  or no change. FM and PKTFM also accept 15000, 10000 and 7000 Hz.
- Parsers of `get_rig_info` must accept `currVFO` and `otherVFO` in place of
  `VFOA` and `VFOB`. The two rows and CRC are unchanged in structure.
  Unavailable fields can be zero or `None`. In satellite mode the current
  row carries TX when Sub is active. See [IC-9700 targeting](rigs/icom/ICOM.md#ic-9700-main-and-sub).

### Structure renovation

The renovation of HAMLIB working storage was done with three goals:

- Eliminate problems due to having structures within structures, which caused alignment
  issues between applications and shared libraries.
- Separate API definitions from HAMLIB internal data.
- Plan for the future.

Many of the internal HAMLIB data structures have been moved out of the rig_struct
area into their own heap buffers, and are addressed by pointers. Any application that
wishes to access these structure will have to add a new `#include` statement and
use a macro defined in that `.h` file to obtain the address.

| Structure | Old reference | Include file | New Pointer |
| --------- | ---------------- | ----------------- | ------------ |
| Rig state | `rig->state` | `<hamlib/rig_state.h>` | `HAMLIB_STATE(rig)` |
| Rig CAT port | `rig->state.rigport` | `<hamlib/port.h>` | `HAMLIB_RIGPORT(rig)` |
| Rig PTT port | `rig->state.pttport` | `<hamlib/port.h>` | `HAMLIB_PTTPORT(rig)` |
| Rig DCD port | `rig->state.dcdport` | `<hamlib/port.h>` | `HAMLIB_DCDPORT(rig)` |
| Amplifier state | `amp->state` | `<hamlib/amp_state.h>` | `HAMLIB_AMPSTATE(amp)` |
| Amplifier port | `amp->state.ampport` | `<hamlib/port.h>` | `HAMLIB_AMPPORT(amp)` |
| Rotator state | `rot->state` | `<hamlib/rot_state.h>` | `HAMLIB_ROTSTATE(rot)` |
| Rotator port | `rot->state.rotport` | `<hamlib/port.h>` | `HAMLIB_ROTPORT(rot)` |
| Rotator port2 | `rot->state.rotport2` | `<hamlib/port.h>` | `HAMLIB_ROTPORT2(rot)` |

### Separate definitions
Previously, including `hamlib/rig.h` in an application defined not only the API functions
and constants needed to use HAMLIB, but everything needed by HAMLIB itself. This may
have caused conflicts with the app's own symbols("namespace pollution"), or just added to
compilation time. Some(many?) of these are now kept solely within HAMLIB. Including
`hamlib/rig.h` should be just enough to call the API functions.

### Future considerations
Giving the port structure some flexibility allows more connection options - Bluetooth ports,
audio streaming, more secure connections, etc are future possibilities.
