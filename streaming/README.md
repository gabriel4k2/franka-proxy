# Panda joint streaming

Send joint targets from Python. The server uses Ruckig to follow the newest target
through one persistent libfranka control session.

**Experimental: not validated on a robot or built on Windows.**

Stop the legacy `franka_proxy` before using this server. They must not control the
robot together.

## Build and test

Use the lab's existing vcpkg installation and a robot-compatible libfranka.
Required packages: `franka`, `asio`, `nlohmann-json` and **Ruckig 0.15.3**.

Install Ruckig once, using the same triplet as libfranka:

```text
vcpkg install "ruckig[core]" --classic
```

For the Windows lab installation, specify `"ruckig[core]:x64-windows"`.
If its port offers another version, resolve that first; do not relax the version
check.

From this repository's root, configure with the existing toolchain:

```text
make streaming-configure VCPKG_TOOLCHAIN="/path/to/vcpkg/scripts/buildsystems/vcpkg.cmake"
make streaming-test
```

This builds the server and runs offline control, network and Python-client tests.
**It does not connect to the robot.** Offline tests do not establish safe motion
or correct hardware timing.

Build output:

- Linux: `out/build/streaming`
- Windows: `build-streaming` (`Release` for the Visual Studio generator)

The executable's `--help` is also hardware-free. Normal startup connects to the
robot. On Windows, check dependency DLL deployment before hardware use.

## Use from Python

Add `streaming/python` to `PYTHONPATH`. Import `FrankaStream` from `franka_stream`.
It uses only Python's standard library.

The client connects to the **server PC**, normally `127.0.0.1:5000`, not the robot's
FCI address. Only one client connection is supported.

Constructing the client connects but does not start control.

| Method          | What it does                                  |
| --------------- | --------------------------------------------- |
| `start(require_gripper=False)` | Begin control at rest; optionally require gripper capability |
| `set_target(q, gripper=None)` | Submit seven absolute joint angles plus optional binary fingers |
| `get_state()`   | Read measured joints, status and diagnostics  |
| `stop()`        | Brake and end control                         |
| `close()`       | Stop if started, then close the connection    |

Normal context-manager exit also closes the client. After stopping, call `start()`
explicitly before sending more targets.

**Timing reflexes are retried; nothing else is.** Windows gives no real-time
guarantee, so a descheduled control thread can miss FCI packets and the robot
aborts with `communication_constraints_violation` (the lab proxy's clients retry
likewise). When that is the *only* recorded reflex error and the robot is in
Reflex mode, the server waits for the arm to stop, calls
`automaticErrorRecovery()`, waits for 300 ms of uninterrupted rest, reapplies
impedance/collision settings and restarts control **holding at the measured
pose** (the pre-reflex target is dropped). If the arm is still settling at that
control entry, the motion is cancelled before any command and re-entered after
rest (at most 3 times). A `target` sent meanwhile waits up to 8 s and is then
validated against fresh state. At most
`--timing-retries N` (default 3) recoveries per 10 s; beyond that, or with `0`,
the stream fails closed as before. Collision, limit, user-stop and mixed reflexes
always fail closed. Each retry is logged with local time on the server's stderr,
and state reports `recoveries` (since `start`) and `last_recovery` (the libfranka
message, including success rate and lost packets).

A libfranka **network/transport exception is fatal**: a request failure returns
`ok=false`, `restart_required=true` and a diagnostic, then closes the client and
listener. A transport exception in the arm-control worker also terminates the
server. Exit status is nonzero; no libfranka object is silently reconnected or
reused. Python closes its connection on a restart-required reply and never retries.
Check the robot/FCI state and network, then restart the server manually. This does
not fix real-time timing. Idle disconnects are detected on the next state/control
operation, not by background idle polling. Ordinary validation errors and
non-timing control/reflex failures retain their existing handling.

**Targets replace each other; they are not queued.** Pace your updates rather
than submitting a trajectory in a tight loop. The server owns the 1 kHz loop.

Acceptance is not arrival. Even the state's `sequence` only reports a consumed
target. Monitor state for faults; do not count acknowledgements as completed motion.
The client closes after ambiguous I/O failures rather than retrying.

## Optional Panda gripper

The operator can enable `--with-gripper` at server launch. Default behavior is
still arm-only. This opens a separate libfranka gripper connection and reads width;
it never homes or moves fingers at startup. Check homing and mounted fingers
manually: invalid maximum width fails rather than triggering automatic recovery.

`get_state()` adds `gripper` (null when disabled), containing measured `width_m`,
`max_width_m`, `is_grasped`, gripper `robot_time`, latest accepted `command`,
`issued_command`, `busy` and `command_succeeded`. Width is in **metres**, not the
legacy Python controller's integer millimetres. Reads work without starting control.
The last result is meaningful after an issued command finishes; it is not a
per-target acknowledgment. Arm and gripper state are not synchronized.

Use `start(require_gripper=True)` before submitting combined targets. An old or
arm-only server is rejected before control starts. Optional `set_target` gripper
values use **executor polarity**: `+1` open, `-1` close/grasp, `0` retain the last
intent (including leaving the initial opening untouched). An omitted gripper field
leaves it alone. Raw LIBERO polarity must be inverted by the policy adapter.

The gripper runs move/grasp on a separate async worker, never on the 1 kHz arm
callback. Open moves to the homed maximum; close grasps toward zero at **0.05 m/s,
20 N**, accepting objects up to the homed width. These fixed bring-up settings
need operator/tool validation; this is binary control, not native LIBERO OSC.
Repeated signs do not restart a command. A reversal waits for the current command
to finish, and only the latest pending sign is retained. A failed grasp is exposed
without retry; opening failures and libfranka exceptions reject subsequent requests.

Target validation covers joints and gripper intent before acceptance. A rejected
request asks the arm to brake and cancels gripper work. Stop/disconnect discards
pending gripper intents and stops in-flight motion; it does not automatically open
or release an object. A process crash/network failure cannot guarantee cancellation.
The arm's 0.5 s target watchdog does not cancel an independent gripper operation.
Acceptance means submission, not arrival or grasp success. Deploy the updated
server binary **and** Python module together. Hardware behavior and Windows remain
unverified; existing offline tests do not exercise a physical gripper.

## Limits and stopping

- Each target joint must stay within the Panda limits plus a 0.01 rad margin,
  and within **0.2 rad** of its latest measured position.
- Targets are rejected if published state is older than **100 ms**.
- After **0.5 s without a valid target**, the server brakes and holds. A fresh
  target can resume tracking. State polling does not refresh this watchdog.
- Stop or disconnect requests braking and session termination. A process crash
  or lost robot connection cannot guarantee software braking.

Motion limits are fixed in [control.hpp](src/control.hpp).
**The legacy proxy's `speed_factor` has no effect.** Joint checks are not collision
avoidance or proof of stopping clearance.

Realtime scheduling is enforced by default. See `--help` for server options.
The protocol has no authentication; keep it on a trusted, isolated network.

## Reusing FK/IK

The existing math helpers work without running the legacy proxy. Do not construct
its remote controller alongside streaming, even just to obtain state.

`ik_fast_closest` expects a base-to-joint-7 transform, not a TCP transform:

```text
target_base_T_j7 = target_base_T_tcp × tcp_T_j7
```

Use the calibrated tool transform and fresh measured joints as the IK seed.
Repository defaults are not proof of the mounted tool's calibration.
