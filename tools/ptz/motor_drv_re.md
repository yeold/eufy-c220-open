# motor_drv.ko — full field-level reverse engineering

All addresses are **offsets inside `.text`** (the module is a relocatable `.ko`
with `.text` VMA 0; add the load base to get a runtime address). Symbol names
are intact in the ELF, so they are quoted directly.

Key globals:

| symbol | .bss | size |
|---|---|---|
| `g_motor_status` | `0x000` | 160 (`0xa0`) |
| `curr_phase` | `0x0a0` | 2 |
| `g_motor_hrtimer` | `0x0a8` | 2 × 0x30 (`hrtimer` structs) |
| `g_motor_cb` | `0x108` | 4 |

`g_motor_status` is **not** an array of two structs. It is one struct whose
per-axis fields are **interleaved ints**: axis 0 at `+off`, axis 1 at
`+off+4`. Every access is `ldr rX, [base, rIdx, lsl #2]` with
`rIdx = axis + K`, i.e. `base + 4*(axis+K) = base + 4K + 4*axis`.

Because `MOTOR_DRV_CMD_INIT` does `_copy_from_user(g_motor_status, arg, 92)`
(`motor_ioctl+0x38`…`+0x42`), **payload int *k* is literally the int at
`g_motor_status + 4k`**. That is the whole trick to the INIT layout.

---

## 1. INIT — `0x6d01`, 92 bytes = 23 ints

```
4d4:  ubx r2,r1,#8,#8 ; cmp r2,#109 ; ...     ; type must be 0x6d
510:  movs r2,#92 ; mov r1,r8 ; mov r0,r5 ; bl _copy_from_user   ; dest = g_motor_status
51a:  cbz r0, 558
558:  ldrb r3,[r5,#0x5c] ; cbnz r3, 58e      ; already inited -> skip gpio_request
55e:  ldr r0,[r5,#0x38] ; bl motor_gpio_init ; +0x38
564:  ldr r0,[r5,#0x40] ; bl motor_gpio_init ; +0x40
56a:  ldr r0,[r5,#0x48] ; ...
570:  ldr r0,[r5,#0x50]
576:  ldr r0,[r5,#0x3c]
57c:  ldr r0,[r5,#0x44]
582:  ldr r0,[r5,#0x4c]
588:  ldr r0,[r5,#0x54]
58e:  movs r3,#1 ; strb r3,[r4,#0x5c] ; movs r0,#0   ; -> return 0, unconditionally
```

Order of `motor_gpio_init` calls: `0x38, 0x40, 0x48, 0x50` (axis 0's four
windings) then `0x3c, 0x44, 0x4c, 0x54` (axis 1's). Note this block only runs
on the *first* INIT; a second INIT just re-sets `0x5c`.

`motor_gpio_init` (`+0x20`):

```
480: cmp.w r0,#288 ; bcc 498        ; gpio >= 288 -> "gpio[%d] is not valid", return 0
498: movs r1,#0 ; bl gpio_request   ; <0 -> printk "can't request gpio[%d], label: %s", return 0
4ae: bl gpio_to_desc
4b4: movs r1,#0 ; bl gpiod_direction_output_raw  ; <0 -> printk "can't request output direction", return -err
```

**INIT can never fail.** `motor_ioctl` discards every `motor_gpio_init` return
value and ends with `movs r0,#0`. A bad/occupied/wrong GPIO number produces a
`dmesg` line at most and still returns 0.

### Field map

| payload | offset | read at | meaning |
|---|---|---|---|
| `int[0]` | `+0x00` | `0x294`, `0x2f0`, HOME `0x90e` | H travel limit, **in steps**; position counter is clamped to `[0, int[0]]` |
| `int[1]` | `+0x04` | `0x294`(V), HOME `0x928` | V travel limit, in steps |
| `int[2]` | `+0x08` | `0x192`, `calc_remaining_time+0x12` | H speed scale: `pps = int[2] * GO_int[2] / 100` |
| `int[3]` | `+0x0c` | same, `+4` | V speed scale |
| `int[4]` | `+0x10` | cmd4 `0x770` | H min-move deadband, **milli-steps** (`/1000`): an absolute re-target smaller than `int[4]/1000` steps is ignored |
| `int[5]` | `+0x14` | cmd4 `0x7b0` | V deadband |
| `int[6]` | `+0x18` | `0x1c2`, `0xa18`, `0x9e6` | H "warm-up region", milli-steps: compared as `int[6]/1000` against steps already taken (`+0x88`) |
| `int[7]` | `+0x1c` | same `+4` | V warm-up region |
| `int[8]` | `+0x20` | `0x15e` | H homing bound A (only used when `+0x5d != 0`) |
| `int[9]` | `+0x24` | `+4` | V homing bound A |
| `int[10]` | `+0x28` | `0x26e` | H homing bound B |
| `int[11]` | `+0x2c` | `+4` | V homing bound B |
| `int[12]` | `+0x30` | `0x696`, HOME `0x938` | H **extra (uncounted) warm-up pulses** injected after every direction reversal |
| `int[13]` | `+0x34` | `+4` | V same |
| `int[14]` | `+0x38` | `0x55e`, `0x236` | **H winding 0 GPIO** (`gpioBlack`) |
| `int[15]` | `+0x3c` | `0x576`, `0x23a` | **V winding 0 GPIO** |
| `int[16]` | `+0x40` | `0x564`, `0x23e` | **H winding 1** (`gpioYellow`) |
| `int[17]` | `+0x44` | `0x57c` | **V winding 1** |
| `int[18]` | `+0x48` | `0x56a`, `0x246` | **H winding 2** (`gpioBrown`) |
| `int[19]` | `+0x4c` | `0x582` | **V winding 2** |
| `int[20]` | `+0x50` | `0x570`, `0x24e` | **H winding 3** (`gpioBlue`) |
| `int[21]` | `+0x54` | `0x588` | **V winding 3** |
| `int[22]` | `+0x58` | `0x622`, `0x740`, `0x892`, `0xa26` | `moveMode` (compared to 1) — matches `"moveMode": 1` in `tl_motor.json` |

**The GPIOs are interleaved per winding, H then V — not `int[7..14]`.**
`ptz_bin`'s original layout (H at `int[7..10]`, V at `int[11..14]`) put the
pins at `+0x1c..+0x38`, of which only `int[14]=71` landed on a real driver
field (`+0x38`, H winding 0 — and it is 71, the *vertical* blue wire); the
other seven real GPIO slots (`+0x3c..+0x54`) were left at 0 and the driver
therefore drove **GPIO 0** four times per step on the horizontal axis and GPIO 0
for all four vertical windings. `gpio_request(0)` succeeds on this SoC, so
nothing reported an error.

---

## 2. POSITION_GET — `0x6d02`, 12 bytes out

```
598:  movs r3,#0 ; strh r3,[sp,#6]        ; bytes 2..3 = 0
59e:  ldrb r3,[r5,#0x5f] ; strb r3,[sp,#4] ; out[0] = +0x5f  (H "coils energised")
5ac:  ldrb r3,[r5,#0x60] ; strb r3,[sp,#5] ; out[1] = +0x60  (V)
5b4:  ldr r3,[r5,#0x80] ; str [sp,#8]      ; out[4..7] = H position (steps)
5ba:  ldr r3,[r5,#0x84] ; str [sp,#12]     ; out[8..11] = V position (steps)
5c0:  bl _copy_to_user(r8, sp+4, 12)
```

* byte 0/1 = `0x5f`/`0x60` = the per-axis **coil-output-enable** flag, set to 1
  by `motor_enable` (`0x414: strb r3,[r4,#0x5f]`) and cleared by
  `motor_disable` (`0xfc`). It is 1 only while an axis is actively being driven
  (and stays 1 after the last step if the timer stopped on a 0 period — see
  §3). It is **not** a "position" or "error" code.
* bytes 2..3 are always zero.
* int at 4 = `+0x80` = current position in **steps**, `int at 8 = +0x84`.
  Both are clamped to `[0, INIT int[0]/int[1]]` — see `0x2b2`:

```
2b2: add.w r1,r5,#32 ; ldr r2,[r4,r5,lsl #2]   ; r2 = int[0] (limit)
2c0: ldr r0,[r4,r1,lsl #2]                      ; r0 = +0x80 position
2c4: cmp r0,r2 ; it cc ; addcc r2,r0,#1
2ca: str.w r2,[r4,r1,lsl #2]                    ; position = min(position+1, limit)
```

So with `INIT int[0] = 1` the position can only ever read 0 or 1.

The separate "move finished / idle" flags at `+0x9c`/`+0x9d` (set to 1 when the
step countdown hits zero, `0x32c`) are **not** returned to userspace.

---

## 3. GO — `0x6d03`, 16 bytes in

```
5d4:  ldrb r3,[r5,#0x5c] ; cbnz r3, 5e2      ; +0x5c must be 1
5da:  printk("motor not inited yet!\n") ; return -1
5e2:  ldrb r3,[r5,#0x5e] ; cbz r3, 5f4       ; +0x5e (homing) must be 0
5e8:  printk("motor is in reset process, please wait!\n") ; return -16 (-EBUSY)
5f4:  movs r2,#16 ; mov r1,r8 ; add r0,sp,#4 ; bl _copy_from_user   ; -> sp+4..sp+19
602:  ldr r0,[sp,#4]                          ; int[0] = axis
604:  add.w r3,r5,r0,lsl #2 ; ldr r6,[r3,#0x6c]   ; old target[axis]      (NO axis bounds check)
60a:  bl motor_disable(axis)                  ; all 4 coils low, +0x5f[axis]=0
614:  bl motor_timer_stop(axis)               ; hrtimer_cancel
61e:  strb r6,[base+axis,#0x9c]               ; idle flag = (old target == 0)
622:  ldr r3,[r4,#0x58] ; cmp r3,#1 ; beq 63a ; if moveMode != 1: disable+stop the OTHER axis
63a:  ldr r0,[sp,#16] ; cmp r0,#0 ; beq 4ee    ; int[3] == 0  -> return 0, nothing happens
642:  ldr r3,[sp,#4]  ; ldr r1,[sp,#12]
646:  add r2,r3,#0x24 ; str r1,[r4,r2,lsl #2] ; +0x90+4*axis = int[2]   <-- SPEED
652:  str r0,[r2,#0x6c]                        ; target[axis] = int[3]   <-- signed, relative
658:  ldrb r2,[r4+axis,#0x7c]                  ; direction flag
65c:  ble 67a                                  ; flags from `cmp int[3],#0`
660:  ldrb r2,[sp,#8] ; strb r2,[r4,#0x5d]     ; int[1] low byte -> homing dir flag
66a:  bl motor_enable(axis) ; movs r2,#0 ; movs r3,#0 ; bl motor_timer_start(axis,0,0)
```

### Payload

| field | effect |
|---|---|
| `int[0]` | axis, **0 = horizontal, 1 = vertical**. Used to index `g_motor_status` and the hrtimer array with **no bounds check** — any other value walks off the struct. |
| `int[1]` | only its **low byte** is used, and only written to `+0x5d`, which is read **only while `+0x5e` (homing) is set** (`motor_timer_fn 0x14a`). For a normal GO it is dead. Send **0**: a non-zero value selects the alternate `+0x20`/`+0x28` limit checks in the timer, which with `INIT int[8..11] = 0` will cancel positive moves. |
| `int[2]` | **speed**. This is the field the app clamps to `>= 10`. `pps = min(int[2] * INIT_int[2] / 100, 200)`. |
| `int[3]` | **signed relative step count**. `0` → return 0 with no motion at all. Negative drives the phase table backwards. |

`ptz_bin` sent speed in `int[1]` and `int[2] = 0`, i.e. speed landed in the
dead homing-direction field and the real speed field was 0. That alone stops
all motion (see §4).

### Silent rejections (GO returns 0 but no step is scheduled)

`motor_timer_fn` runs the limit logic before it ever computes a period
(`0x144`–`0x190`, reached with `+0x5e == 0`):

```
178:  ldr r1,[base+4*axis,#0x80]     ; position
17c:  bne 290                        ; position != 0 -> 0x290
186:  ldr r6,[target]
188:  bge 290
18e:  str r1,[target]                ; position == 0 && target < 0  ->  target = 0
...
290:  ldr r0,[base+4*axis]           ; int[0] = travel limit
294:  cmp r1,r0 ; bcc 190            ; position < limit -> run
29e:  ldr r1,[target]
2a0:  cmp r1,#0
2a4:  strgt r0,[position]            ; position >= limit && target > 0
2a8:  strgt #0,[target]              ;   -> position = limit, target = 0
```

So:

* **position == 0 → every negative GO is silently zeroed.**
* **position >= INIT int[0] → every positive GO is silently zeroed** (and the
  position is snapped to the limit).
* `target == 0` → returns 0 before touching anything (`0x63e`).

With `INIT int[0] = 1`: the first positive GO is allowed, moves the position to
1, and after that *every* positive GO is refused at `0x294`. Combined with the
zero period below, that is one step for the entire session.

---

## 4. Timing — hrtimer, one re-arm per step, period is derived from the speed

`init_module` → `motor_timer_init` (`0xb50`) does
`hrtimer_init(&g_motor_hrtimer, CLOCK_MONOTONIC, HRTIMER_MODE_REL)` and
`hrtimer_init(+0x30, ...)`, both with `function = motor_timer_fn`, and stores
`motor_timer_fn` in `g_motor_cb`.

`motor_timer_start(axis, u64 ns)` (`0xad0`) converts ns → `ktime_t` (dividing
by the 1e9 magic `0x36b4a597_89705f41`) and calls
`hrtimer_start_range_ns(&g_motor_hrtimer + 0x30*axis, ktime, 0, 0)`.
GO always passes `ns = 0` (`0x66e: movs r2,#0 ; movs r3,#0`), i.e. fire now.

`timer_func_callback` (`0xa88`) is the `hrtimer.function`; it calls
`g_motor_cb(axis)` = `motor_timer_fn(axis)` and:

```
aa4:  blx r3                     ; period = motor_timer_fn(axis)
aa8:  cmp r0,#0 ; beq a9a        ; period == 0 -> HRTIMER_NORESTART, timer dies
ab2:  hrtimer_forward(timer, ktime_get(), period)
```

Inside `motor_timer_fn` the period is computed at `0x190`:

```
190:  add.w r3,r5,#2 ;  ldr.w r0,[r4,r3,lsl #2]   ; r0 = INIT int[2] (this axis)
196:  add.w r3,r5,#36 ; ldr.w r6,[r4,r3,lsl #2]   ; r6 = GO int[2]   (this axis)
1a2:  mul.w r1,r6,r0                              ; r1 = speed * scale
1a6:  cmp r1,#19999
1a8:  itett ls
1aa:  ldrls r2,=0x51eb851f
1ac:  movhi r2,#200                               ; >19999 -> 200
1ae:  umullls r2,r3,r1,r2 ; lsrls r2,r3,#5        ; r1/100  (0x51eb851f/2^37 == 1/100)
1b4:  cmp r6,#0 ; beq 2ae                         ; speed == 0 -> period = 0
1b8:  cbz r0,1f0                                  ; scale == 0 -> period = 0
1e6:  adr r1,3c0 ; ldrd r0,r1,[r1]                ; r0:r1 = 1e9
1ec:  bl div64_u64                                ; period_ns = 1e9 / pps
1f0:  str r0,[base+4*axis,#0x64]                  ; +0x64/+0x68 = period
```

So, unambiguously:

```
pps       = min( GO.int[2] * INIT.int[2] / 100 , 200 )     /* steps per second */
period_ns = 1_000_000_000 / pps
```

* `speed` is a **percentage of `INIT int[2]`**, with a hard driver ceiling of
  **200 pps (period floor 5 ms)**. Above `GO.int[2]*INIT.int[2] == 19999` the
  value saturates at 200. So `INIT int[2] = 800` (= `maxPpsHz`) and
  `GO.int[2] = 100` gives 800 → clamped to 200 pps. Any `GO.int[2] >= 25` with
  `INIT int[2] = 800` is already at the ceiling.
* **If either value is 0, `period_ns` becomes 0, `motor_timer_fn` still drives
  one phase pattern and returns 0, and `timer_func_callback` does
  `HRTIMER_NORESTART`.** One single 5 ms-less pulse, then the timer is dead
  until the next GO. That is exactly the reported symptom: GO returns 0, the
  coils twitch once, POSITION_GET ticks by one, and nothing else happens.

### The step itself

`0x1f8`: if `target <= 0` go to the reverse path; otherwise
`phase = (phase+1) & 7` (`+0xa0` per axis), then `target--` and
`position = min(position+1, limit)`, then a `tbb` jump table at `0x266`
(`68 78 7d 7f 88 8d 9a a3`) drives four GPIOs through `gpiod_set_raw_value`:

| phase | w0 w1 w2 w3 |
|---|---|
| 0 | 1 0 0 0 |
| 1 | 1 1 0 0 |
| 2 | 0 1 0 0 |
| 3 | 0 1 1 0 |
| 4 | 0 0 1 0 |
| 5 | 0 0 1 1 |
| 6 | 0 0 0 1 |
| 7 | 1 0 0 1 |

A textbook 4-wire full/half-step sequence: 8 timer ticks per electrical
revolution, i.e. 2 full steps. Reverse (`0x2d2`) decrements the phase instead.

`+0x74` is a per-axis countdown seeded from `INIT int[12]` on every direction
reversal (`0x696`) and by HOME (`0x942`); while non-zero the timer emits an
extra pulse **without** decrementing `target`.

---

## 5. Other subcommands (for completeness)

* `0x6d04` — **undocumented in the README**: 20 bytes in, 5 ints.
  `int[0]` low byte → `+0x5d`; `int[1]` → `+0x90` (H pps scale for this move);
  `int[2]` → `+0x94`; `int[3]`/`int[4]` = **absolute** H/V targets (the driver
  subtracts the current position, `0x77a`, and applies the `int[4]`/`int[5]`
  deadband). Moves both axes from one ioctl.
* `0x6d05` STOP — `motor_disable(0/1)` + `motor_timer_stop(0/1)` (`0x9ac`),
  returns 0. Does not clear targets or the homing flag.
* `0x6d06` HOME — 1 int, must be `<= 2` else `printk("invalid motor index!")`
  and `-EINVAL` (`0x874`). Sets `+0x5d = 0`, `target = -(limit+10)`,
  `+0x90 = 100`, `+0x9c = 0`, `+0x5e = 1`, `+0x74 = int[12]`, then enables and
  starts the timer. Refuses (`-EBUSY`) if `+0x5e` is already set *and*
  `moveMode != 1`.
* `0x6d08` remaining time — returns a 32-bit ms estimate built from
  `|target| + +0x74` and the same pps formula.
* `0x6d63` version — 3 bytes `{1,3,4}`.

---

## 6. Why the current `ptz_bin` does nothing, and the fix

Four independent defects, all confirmed against the disassembly:

1. **Speed in the wrong GO field.** `int[1]` is dead for normal moves; `int[2]`
   is the speed. `ptz_bin` sent `{axis, speed, 0, steps}`.
2. **`period_ns = 0`.** `INIT int[2]/int[3]` were 0 *and* `GO.int[2]` was 0, so
   `motor_timer_fn` returns 0 and the hrtimer is never re-armed: exactly one
   pulse per GO call.
3. **GPIOs at the wrong INIT offsets.** Only 4 of the 8 real slots were
   written and one of those (71) is the wrong axis; the rest were GPIO 0.
   Correct order is interleaved `H,V` per winding at `int[14..21]`.
4. **`int[0]/int[1] = 1`** made the travel limit one step, so the position
   counter saturated at 1 and every later positive GO was rejected at `0x294`.

### Correct INIT payload (23 ints)

```
int[0]  = 4004    H travel limit, steps   (352 deg * 11.377 steps/deg)
int[1]  =  853    V travel limit, steps   ( 75 deg * 11.377)
int[2]  =  800    H maxPpsHz              (tl_motor.json)
int[3]  =  800    V maxPpsHz
int[4]  =    0    H min-move deadband (milli-steps)
int[5]  =    0    V min-move deadband
int[6]  = 11377   H warm-up region (milli-steps -> 11 steps)
int[7]  = 11377   V warm-up region
int[8]  =    0    H homing bound A   (unused when GO int[1] == 0)
int[9]  =    0    V homing bound A
int[10] =    0    H homing bound B
int[11] =    0    V homing bound B
int[12] =    0    H extra warm-up pulses per reversal (0 = none)
int[13] =    0    V extra warm-up pulses
int[14] =   72    H winding0   int[15] = 68   V winding0
int[16] =   73    H winding1   int[17] = 69   V winding1
int[18] =   74    H winding2   int[19] = 70   V winding2
int[20] =   75    H winding3   int[21] = 71   V winding3
int[22] =    1    moveMode
```

### Correct GO payload (16 bytes)

```
int[0] = axis         0 = horizontal, 1 = vertical
int[1] = 0            (low byte would set the homing direction flag only)
int[2] = 100          speed %, pps = 100*800/100 = 800 -> clamped to 200 pps
int[3] = steps        signed, RELATIVE. 0 is rejected silently.
```

`steps` must be positive while `position < int[0]`, and must not exceed
`int[0] - position` unless you want the position counter to saturate (the motor
keeps turning regardless). Negative moves are refused while `position == 0`;
after `HOME` (which drives past zero until the mechanism stalls) the position is
negative-ish/zero-ish and negative moves become possible.

### Still not determined

* Which physical direction is "positive" for each axis (phase order + wiring).
  Unknown without hardware; try a small `steps=50` and watch.
* The exact intended unit of `int[4]`/`int[6]` (they are divided by 1000, so
  milli-steps is the only reading consistent with the config file; both
  `warmUpSteps` and `stepsPerDegree` being 11377 in `tl_motor.json` is itself
  suspicious — 4096/360 = 11.3778, i.e. 4096 half-steps per revolution, which
  is a stock 28BYJ-48 gearbox ratio).
* Whether `int[22]` is really "moveMode" or "motor count"; the `cmp #1` sites
  are consistent with `moveMode: 1` in the config (parallel axes, max() of the
  two estimated times, and concurrent homing allowed).
