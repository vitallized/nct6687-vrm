# NCT6687 eSIO VRM

CPU (and optional GT) VRM telemetry read through the NCT6687 eSIO SMBus master, then published as hwmon.

## Language

**eSIO window**:
The NCT6687 EC page/index/data ports used to talk to the on-chip SMBus master.
_Avoid_: LPC mailbox, Super-I/O dump, classic NCT SMBus host

**eSIO mailbox**:
One SMBus-master transaction (proto, START, status, payload) over the eSIO window.
_Avoid_: ByteIO, C ByteIO, host SMBus

**PAGE sample**:
One PMBus PAGE’s VOUT, VIN, IOUT, IIN, POUT, PIN, and TEMP after decode to millisi. IOUT is `READ_IOUT` (Direct, 0.1 A per count). IIN is `READ_IIN` (Direct, 0.01 A per count). PIN is `READ_PIN` (Direct, 1 W per count). Read order is VOUT, IOUT, POUT, PIN, IIN, VIN, TEMP: the words that are compared with each other are read back to back. Efficiency is `POUT/PIN` capped at 100%, not another register.
_Avoid_: rail decode, full scan, sensor poll

**millisi**:
Integer thousandths used by both kernel C and the userspace reader (mV, mA, mW, m°C).
_Avoid_: SI float, raw PMBus word

**DKMS splice**:
The small hooks pasted into distro `nct6687.c` so the VRM include builds inside `nct6687.ko`.
_Avoid_: second module, fork, vendor tree

**overlay**:
This project mutates the distro `nct6687d` DKMS tree after install and again after upgrade. It does not ship `nct6687d`.
_Avoid_: vendor, pin, owned nct6687d package

**VRM data header**:
The members that live on `nct6687_data` for VRM cache, hist, and PAGE/VOUT_MODE state. Spliced as an include inside that struct.
_Avoid_: STRUCT_FIELDS, Python field list

**software hist**:
Per-device min/max of PAGE samples, plus the stock VRM MOS thermistor (`temp3`). A negative IOUT, IIN, POUT, or PIN, and a PAGE or controller temperature above 200 °C, is logged and not published; the live value stays at the last published reading, so it cannot become the high. On PAGE 1 a negative current or power is published as 0, because an idle iGPU reads just below zero. IOUT, IIN, and PIN are two's complement Direct. POUT can still be a LINEAR11 spike. VOUT/VIN/TEMP still take the signed value. POUT and PIN are published as `power*_input_lowest` / `power*_input_highest` so `sensors` prints lowest then highest.
_Avoid_: hwmon chip min

**lite sample**:
A demand refresh that reads VOUT, IOUT and POUT only, for `vrm_cpu`. A **full sample** reads every word, just before the next poll of a reader that shows more than `vrm_cpu`, and at least every 2 s. Every channel but `vrm_cpu` shows the last full sample.
_Avoid_: partial scan, fast sample

**GT session**:
The PAGE 1 read, in a window of its own, only while somebody reads a GT channel. For slow readers it follows the full sample and is published with it. Next to a reader faster than 400 ms it runs in the gap after a published sample. It ends on PAGE 0.
_Avoid_: second rail scan, GT poll

**eSIO session**:
The demand session's hold on the eSIO window under `EC_io_lock`. Inside it the window is known idle after the session's own op, so the idle check is skipped, and `vrm_fast=1` applies (no port pause). The `/dev/port` helper never opens one.
_Avoid_: lock scope, fast mode

**VRM demand**:
A VRM sysfs read (not a fan/temp attr) returns the cached PAGE sample and does not wait on the eSIO mailbox. A steady burst interval prefetches the next refresh so the sample is tens of milliseconds old, not a full interval. Without a known rhythm the read itself starts a refresh. Background (fan/temp hook) stays 1 Hz and uses that same refresh. Consecutive PAGE failures back off (HZ/4 → 8 Hz).
_Avoid_: 1 Hz as the HUD rate

**extra read**:
A read by a second reader inside a rhythm that is already locked. It does not move the prefetch or start a refresh while the sample is under 1 s old. Two readers at one rate share one sample per interval, timed for the read after the longer gap.
_Avoid_: outlier, jitter

**stock scan**:
The read of the distro driver's own fans, temperatures and voltages (and CPU SA, Water Flow). Once per poll for a reader at 400 ms or slower, else about 1 Hz. A VRM prefetch runs it when that reader's next poll comes before the next prefetch, so both are equally fresh. Without a prefetch, a worker runs it after the read that found it due. It covers the channels read in the last minute; a colder one is read by its reader.
_Avoid_: full scan, sensor poll

**upgrade persist**:
Re-apply the DKMS splice after a distro `nct6687d` upgrade without unloading the live module. `pre_transaction` is PreTransaction-only — alone it strips live overlay extras; `post_transaction` puts them back.
_Avoid_: install path, --install re-splice

**splice patch**:
The committed `-p1` that is the overlay apply language for the DKMS splice.
_Avoid_: inject_text apply, exact-string inject on the live tree
