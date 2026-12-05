# What `baize_eufy` actually sends to `/dev/motor`

Static analysis of `eufy_fw.bin.extracted/0x6f0000-squashfs/app/baize_eufy`
(stripped ARM EABI5, EXEC, base VMA 0x10000). **File offset = VMA − 0x10000**
for `.text`/`.rodata` (first LOAD segment); `.data`/`.bss` live in the second
LOAD segment (VMA − 0x20000 = file offset, `vaddr 0x430ba0 @ off 0x410ba0`).

No debugger was used; everything below is read out of the instruction stream
and the literal pools.

| what | VMA | file off |
|---|---|---|
| `LoadMotorConfig` (JSON → struct) | `0x21aa78` | `0x20aa78` |
| `TL_MotorInit` (reverse detect + INIT ioctl) | `0x21b590` | `0x20b590` |
| INIT ioctl call site | `0x21b828`–`0x21b838` | `0x20b828` |
| winding swap (reverse) | `0x21b6ac`–`0x21b6d0` | `0x20b6ac` |
| `TL_MotorGo` + speed clamp | `0x21bafc`, clamp `0x21bb30` | `0x20bafc` |
| `TL_MotorGetStatus` (`0x6d02`) | `0x21bc78`, ioctl `0x21bc98` | `0x20bc78` |
| `TL_MotorStop` (`0x6d05`) | `0x21bd94`, ioctl `0x21bdb0` | `0x20bd94` |
| `TL_MotorResetSync` (`0x6d06` HOME) | `0x21be58`, ioctl `0x21be84` | `0x20be58` |
| motor config struct (BSS) | `0x5290d0` | — |
| speed globals (double, .data) | `0x438c50`, `0x438c58` | `0x428c50/58` |
| `"%s/tl_motor.json"` | `0x3361fc` | `0x3261fc` |
| JSON keys `maxAngle`…`warmUpSteps` | `0x336290`–`0x336314` | `0x326290`– |

The 92-byte INIT payload is simply the 23 ints at `0x5290d0`; the pointer is
loaded from GOT slot `0x435ba0` (`ldr r2,[r4,r3]` with `r3=0xba0` at
`0x21b828`) and passed straight to `ioctl(fd, 0x6d01, ptr)` — no copy, no
offset. (This kills the old "payload starts at struct+0x38" idea.)

---

## 1. The 92-byte INIT payload

`TL_MotorInit` (`0x21b590`) first calls `LoadMotorConfig` (`0x21aa78`), which
reads `/oem/usr/config/tl_motor.json` (path built with `"%s/tl_motor.json"`),
`cJSON_Parse`s it, and fills `0x5290d0` in **two passes**: pass 1 = object
`"horizontal"` into `base+0`, pass 2 = object `"vertical"` into `base+4`
(`add r4,r4,#4` at `0x21b144`, loop var `fp`). Per-axis fields therefore land
at even ints for H and odd ints for V — the interleaved layout the driver
expects.

### Per-axis field construction (disassembly at `0x21aff4`–`0x21b034`)

```
r2 = [r4,#16]              ; stepsPerDegree
r3 = [sp,#28]              ; maxAngle
mul  r7,r7,r2  ; r7 = limitMaxAngle * stepsPerDegree
mul  r3,r3,r2  ; r3 = maxAngle      * stepsPerDegree
mul  r8,r8,r2  ; r8 = limitMinAngle * stepsPerDegree
umull r2,r7,r9,r7 ; lsr r7,#6     ; r9 = 0x10624dd3  ->  /1000
...
str r7,[r4,#0x28]   ; limitMaxAngle * stepsPerDegree / 1000
str r3,[r4,#0x00]   ; maxAngle      * stepsPerDegree / 1000
str r8,[r4,#0x20]   ; limitMinAngle * stepsPerDegree / 1000
```

Field-by-field:

| off | int | JSON key | transform |
|---|---|---|---|
| +0x00 | 0 | `maxAngle` | `maxAngle * stepsPerDegree / 1000` (int, trunc) |
| +0x04 | 1 | (V) | same |
| +0x08 | 2 | `maxPpsHz` | raw int |
| +0x0c | 3 | (V) | raw |
| +0x10 | 4 | `stepsPerDegree` | raw int (`vstr s0,[r4,#16]` @ `0x21b218`) |
| +0x14 | 5 | (V) | raw |
| +0x18 | 6 | `warmUpSteps` | raw int (`0x21b15c`) |
| +0x1c | 7 | (V) | raw |
| +0x20 | 8 | `limitMinAngle` | `* stepsPerDegree / 1000` |
| +0x24 | 9 | (V) | same |
| +0x28 | 10 | `limitMaxAngle` | `* stepsPerDegree / 1000` |
| +0x2c | 11 | (V) | same |
| +0x30 | 12 | `gapDegree` | `(int)((double)stepsPerDegree * gapDegree / 1000.0)` (`0x21b168`) |
| +0x34 | 13 | (V) | same |
| +0x38 | 14 | `gpioBlack` H | raw int (`0x21b1dc`) |
| +0x3c | 15 | `gpioBlack` V | raw |
| +0x40 | 16 | `gpioYellow` H | raw (`0x21b1c8`) |
| +0x44 | 17 | `gpioYellow` V | raw |
| +0x48 | 18 | `gpioBrown` H | raw (`0x21b1b4`) |
| +0x4c | 19 | `gpioBrown` V | raw |
| +0x50 | 20 | `gpioBlue` H | raw (`0x21b1a0`) |
| +0x54 | 21 | `gpioBlue` V | raw |
| +0x58 | 22 | `moveMode` | raw int (`str r3,[r4,#0x58]` @ `0x21ab98`) |

`/1000` magic: `movw r9,#0x4dd3; movt r9,#0x1062` → `0x10624dd3`, `umull`
then `lsr #6` (`0x21abf8`, `0x21b014`). The gap double is divided by the
constant `1000.0` (`0x21b408`, bytes `00.. 40 8f 40`).

### With the shipped `config/tl_motor.json`

```
int[0..22] = 4004, 853, 800, 800, 11377, 11377, 11377, 11377,
             0, 0, 4004, 853, 0, 0,
             72, 68, 73, 69, 74, 70, 75, 71, 1
```

92 bytes, little-endian:

```
a40f0000 55030000 20030000 20030000
712c0000 712c0000 712c0000 712c0000
00000000 00000000 a40f0000 55030000
00000000 00000000 48000000 44000000
49000000 45000000 4a000000 46000000
4b000000 47000000 01000000
```

Note the three differences from the payload in `motor_drv_re.md` §6:
`int[4]=int[5]=11377` (stepsPerDegree, not 0), `int[10]=4004`, `int[11]=853`
(limitMaxAngle-derived, not 0), `int[6]=int[7]=11377` (warmUpSteps — that one
matched). Driver-wise `+0x10` and `+0x28` are only read by `0x6d04`/homing, so
this does not change a plain GO, but it is what the vendor sends.

### HW-revision "reverse" swap — the only post-load mutation

`TL_MotorInit` reads `/sys/bus/iio/devices/iio:device0/in_voltage0_raw`
(`0x21b5b4`), `atoi`s it, and classifies it (`0x21b608`–`0x21b7dc`, float
literals at `0x21b9ec`–`0x21ba18`):

| ADC raw | revision | reverse? |
|---|---|---|
| 970 … 1023 | P1 | no |
| 879 … 946 | P2 | **yes** |
| 769 … 833 | P3 | **yes** |
| 648 … 714 | P4 | **yes** |
| 477 … 534 | P5 | **yes** |
| 304 … 373 | P6 | **yes** |
| anything else (incl. file missing) | unknown | no |

If reverse, before the ioctl it executes (`0x21b6ac`):

```
r0=[+0x40]; ip=[+0x50]; r2=[+0x44]; r1=[+0x54]
[+0x40]=ip; [+0x50]=r0; [+0x44]=r1; [+0x54]=r2
```

i.e. **winding 1 ↔ winding 3** on both axes:

```
reverse variant: 4004,853,800,800,11377,11377,11377,11377,0,0,4004,853,0,0,
                 72,68,75,71,74,70,73,69,1
```

then falls into the same INIT ioctl. So byte-exactness on a given unit depends
on that one ADC reading — check `cat .../in_voltage0_raw` on the target.

---

## 2. The 16-byte GO payload

`TL_MotorGo` (`0x21bafc`):

```
r2 = param; if (!param) return -6
if (param->[0] > 1) -> "Invalid motor index", return -1     ; unsigned cmp #1, bhi
if (g_fd < 0) -> return -8
r3 = param->[2]; if (r3 < 10) { r3 = 10; param->[2] = 10; } ; strls, 0x21bb34-0x21bb38
ioctl(g_fd, 0x6d03, param)
```

So the word sent is the caller's struct verbatim, after a `>= 10` clamp on
`int[2]`. Three call sites build it (`0x1fd350`, `0x1fd7e0`, `0x1fea8c`); all
do the same thing:

```
add r4,sp,#8              ; struct on stack
vmov.i32 q8,#0
vst1.8 {d16-d17},[r4]     ; all 16 bytes zeroed -> int[1] is ALWAYS 0
str  r3,[sp,#8]           ; int[0] = axis  (0 or 1, whole word, from param->[4])
vldr d7,[speed_global]    ; 0x438c50 (axis 0) / 0x438c58 (axis 1), init 1.0
vmul.f64 d7,d7,#100.0     ; 0x100.0
vcvt.u32.f64 -> (int)
vstr  ,[sp,#16]           ; int[2] = (int)(speed_fraction * 100)
...
vcvt.s32.f64 -> (int)
vstr  ,[sp,#20]           ; int[3] = signed step delta
```

| int | value | evidence |
|---|---|---|
| `int[0]` | **axis, 0 = H, 1 = V**, as a full 32-bit int | `str r3,[sp,#8]` @ `0x1fea50`; cmp `#1` @ `0x21bb10` |
| `int[1]` | **0** (never written; buffer is zeroed first) | `vst1.8` @ `0x1fea28` |
| `int[2]` | **speed in percent of `maxPpsHz`**: `(int)(g_speed * 100.0)`, default g_speed = 1.0 → **100**; clamped to `>= 10` by `TL_MotorGo` | `0x1fea58`–`0x1fea80`, `0x21bb30` |
| `int[3]` | **signed, RELATIVE step count** = `target_abs − current_pos`, where `target_abs = (int)(full_range_steps * fraction)` and `current_pos` comes from a `0x6d02` POSITION_GET issued a few instructions earlier | `sub r3,r3,r0` @ `0x21fd33c`, `vcvt.s32` @ `0x1fd7d0` |

The speed globals `0x438c50`/`0x438c58` are `double 1.0` in the image
(`.data` file offset `0x428c50`, bytes `00 00 00 00 00 00 f0 3f`), written by a
setter at `0x1fe700` (`vstr d0,[...]` @ `0x1fe780`/`0x1fe794`, per axis). The
PTZ layer passes 0..1, so the wire value is 0..100; **default = 100**.

With `INIT int[2] = 800` that is `pps = min(100*800/100, 200) = 200`.

---

## 3. Coil GPIO assignment order

`LoadMotorConfig` assigns in this order, per axis (`0x21ae54`→`0x21afc4`):

```
gpioBlack  -> winding 0   (+0x38 H / +0x3c V)
gpioYellow -> winding 1   (+0x40 H / +0x44 V)
gpioBrown  -> winding 2   (+0x48 H / +0x4c V)
gpioBlue   -> winding 3   (+0x50 H / +0x54 V)
```

which with the shipped JSON is exactly **winding 0..3 = 72,73,74,75 (H)** and
**68,69,70,71 (V)** — the JSON's own key order, no permutation. The only
reordering is the P2–P6 "reverse" swap of winding 1 ↔ 3 described above.

---

## 4. What else goes out around a move

Every motor ioctl in the binary (`movw r1,#0x6dXX` scan):

| cmd | site | when |
|---|---|---|
| `0x6d01` INIT | `0x21b830` | once, from `TL_MotorInit` |
| `0x6d02` POSITION_GET | `0x21bc98` | **immediately before every GO**, to read the current position and turn the absolute target into a relative step count. Also used by status/query paths |
| `0x6d03` GO | `0x21bb2c` | the move |
| `0x6d05` STOP | `0x21bdb0` | `TL_MotorStop`, arg `r2 = 0` |
| `0x6d06` HOME | `0x21be84` (in `TL_MotorResetSync`) | reset/home only |

* **`0x6d08` (RUNNING_REMAIN_TIME) is never called** — no `#27912` anywhere.
* **`0x6d04` (absolute dual-axis) and `0x6d63` (version) are never called** by
  the app either.
* `TL_MotorResetSync` (`0x21be58`) sends HOME then sleeps, without polling:
  `r7 = (INIT[0]*1000 + 20000) / INIT[2]` ms (and the same with `INIT[1]`/
  `INIT[3]` for the other axis), then `usleep((r7+20)*1000)`
  (`0x21bee0` → `0x21d600`, which is `usleep(ms*1000)`). No REMAIN polling.
* Between GET_STATUS and GO there is **no delay and no other ioctl**.

---

## Not determined

* The ADC value on the actual unit, hence whether the P2–P6 winding swap is
  active there. Read `/sys/bus/iio/devices/iio:device0/in_voltage0_raw` on the
  camera to pick between the two INIT variants.
* Whether the on-device `/oem/usr/config/tl_motor.json` is identical to the
  one in the squashfs image (assumed; the values above are derived from it).
