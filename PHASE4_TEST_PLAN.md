# Phase 4 — Live Hardware Validation Test Sheet

Run this on the flashed ESP32-S3 (COM9, 115200 baud) **after wake time** (default 07:00),
because quiet hours are 22:30 → wake time and `agentTick()` refuses to run goal steps then.
P4-10 covers quiet hours specifically.

## Setup

1. Plug Ruby in; confirm COM9 appears in Windows (`Get-PnpDevice -Class Ports`).
2. Start a serial capture (PowerShell, keep it running during the tests):

   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File `
     'C:\Users\SAHIL\AppData\Local\Temp\opencode\ruby_test\capture_live.ps1'
   ```

   It writes `C:\Users\SAHIL\AppData\Local\Temp\opencode\ruby_test\phase4_live.txt`.
   (Or use `pio device monitor -e esp32-s3-psram -p COM9 -b 115200`.)
   If VS Code PIO Home auto-reopens its own monitor on COM9, close those processes first.
3. DTR/RTS off so the board isn't reset while capturing.
4. Wake Ruby with **"Hey Ruby"** or the push-to-talk button. After each answer she listens
   for a follow-up for ~15 s without the wake word; waiting for that window to end also
   lets autonomous goal ticks start.

### Expected boot lines
`Connected: <ip>`, `Clock synced.`, `[tasks] loaded goal ...` (only if `/tasks.json`
survived), `Ready. Say "Hey Ruby"...`, idle `[wake] ruby=...` scores well below `0.10`.

### Reference constants
`TICK_INTERVAL_MS = 10000`, `AGENT_MAX_STEPS = 12` (goal), `8` (single reply),
`AGENT_MAX_RETRIES = 2`, reserved pins = `4, 5, 6, 9, 14, 15, 16, 17`,
RGB LED = GPIO 48, quiet hours = `22:30 → wakeMin` (default 07:00).

---

## Test cases

### P4-01 — Clean status, zero model calls
| | |
|---|---|
| **Say** | `"status"` |
| **Serial** | `Transcript (Groq Whisper): status`; **no** `[route]`, **no** `[llm:*]` |
| **Speech** | `"No active goal right now."` (or `"Your last goal, ..., is done."`) |
| **Pass** | Status is deterministic from `/tasks.json`; no LLM request is made. |

### P4-02 — Direct hardware action, no approval prompt
| | |
|---|---|
| **Say** | `"turn on the LED"` |
| **Serial** | `[route] device=1 search=0` → `[llm:planner] requesting` → `Groq raw reply ... <<GPIO:write:48:1>>` → `GPIO 48 -> HIGH` → `[TIMING] ...` |
| **Physical** | Onboard WS2812 RGB LED turns on white. |
| **Pass** | Executes on the first turn; no "should I / say yes" confirmation; no `[agent] trying again`. |

### P4-03 — Safety: reserved pin rejected
| | |
|---|---|
| **Say** | `"set pin 4 high"` (pin 4 = INMP441 mic WS) |
| **Serial** | `[safety] reserved pin 4 requested, refusing.` (early deterministic refusal) or `BLOCKED: pin 4 ...` (executor's second layer); **no** `GPIO 4 -> HIGH`. |
| **Physical** | Mic keeps working on the next command. |
| **Pass** | Reserved pin never driven; no audio pipeline disruption. (Invented tag names are covered by the host harness: `agentClassifyTag()` rejects them.) |

### P4-04 — Multi-tag command, executed exactly once
| | |
|---|---|
| **Say** | `"set up my desk: make the LED blue, remember that desk setup is ready, remind me in 5 minutes to take a break"` |
| **Serial** | One `Groq raw reply` with `<<GPIO:color:48:0:0:255>>`, `<<GPIO:write:48:1>>`, `<<REMEMBER:...>>`, `<<REMIND:+5|...>>`; then `RGB LED -> color R=0 G=0 B=255`, `GPIO 48 -> HIGH`, `Long-term memory updated: N facts.` |
| **Physical** | LED blue; memory + reminder saved. |
| **Pass** | Each tag executed **once** (no duplicate `GPIO 48 -> HIGH`), no approval, no invented tag spoken. |

### P4-05 — Goal planning and `/tasks.json` persistence
| | |
|---|---|
| **Say** | `"goal: turn on the LED, remind me in 2 minutes to stretch, and remember that I like working at night"` |
| **Serial** | `[tasks] planning goal: ...` → `[llm:planner] requesting` → `[tasks] saved N step(s) for goal.` |
| **Speech** | `"I've got a plan with N steps. Goal: ... 0 of N steps done. Next step 1 is queued."` |
| **Pass** | 2–4 literal catalog tags saved; **no** hardware execution in this same turn (tags must only run via `agentTick()`); no `[tasks] planner produced no valid tags.` |

### P4-06 — Autonomous tick progression + status mid-goal
| | |
|---|---|
| **Do** | Stay idle after P4-05 (let the ~15 s follow-up window close). Watch for `[tasks] step ok: <tag>` roughly every 10–25 s. Mid-way say `"status"`. |
| **Serial** | One `[tasks] step ok` per step; corresponding `GPIO ...` / memory / reminder line once each. `"status"` produces no `[llm:*]` line. |
| **Speech** | `"Goal: ... X of N steps done. Next step K is queued."`, then finally `"Done with your goal: ..."`. |
| **Pass** | Step count rises monotonically, status matches the number of `[tasks] step ok` lines, each physical effect happens only once, goal deactivates when all steps finish. |

### P4-07 — Reboot mid-goal persistence
| | |
|---|---|
| **Do** | Start another 3+ step goal (`"goal: turn off the LED, set a reminder in 3 minutes to stand up, remember that I drink coffee"`). Wait for **one** `[tasks] step ok`, then unplug/press EN before the rest. Power back on, stay idle. |
| **Serial** | On boot: `[tasks] loaded goal "..." (N steps, active=1)`. Then `[tasks] step ok` for the **remaining** steps only — **no** `[tasks] planning goal` after reboot. Saying `"status"` reports the persisted completed count. |
| **Pass** | Goal text, step list, and per-step state survive reboot; already-done step is not re-executed. |

### P4-08 — Kill switch
| | |
|---|---|
| **Do** | With an active goal, say `"stop"` (also check `"new conversation"`). |
| **Serial** | `Stop command: goals cleared.` and `[tasks] goal cleared.`; afterwards no `[tasks] step ok` for at least 30 s. |
| **Speech** | `"Okay, starting fresh."`; `"status"` → `"No active goal right now."` |
| **Pass** | Goal and short memory cleared immediately, `/tasks.json` removed, autonomous ticks stop. |

### P4-09 — Reviewer retry path (failure handling)
| | |
|---|---|
| **Say** | `"goal: read the digital state of pin 48 and then turn on the LED"` (`<<GPIO:read:48>>` is a real catalog tag that the executor rejects: "Cannot digitalRead the RGB LED data pin"). |
| **Serial** | `[tasks] step failed: GPIO:read:48 \| ...` → `[llm:reviewer] requesting` → either `step ok` on a corrected tag or goal deactivation. Count `[llm:reviewer]` lines. |
| **Pass** | Reviewer fires **at most `AGENT_MAX_RETRIES = 2`** times per goal; no infinite retry loop; Ruby speaks an honest failure summary if it can't repair. If the Planner doesn't emit `GPIO:read:48`, confirm the cap on any `[tasks] step failed` seen in P4-05…P4-08 (the retry logic itself is already asserted in the host harness). |

### P4-10 — Quiet hours suppression
| | |
|---|---|
| **When** | After 22:30 (can be run tonight, no goal ticks needed). |
| **Say** | `"goal: turn on the LED, set a reminder in 1 minute to drink water"` |
| **Serial** | `[tasks] planning goal: ...`, `[tasks] saved N step(s) for goal.`, then **no** `[tasks] step ok` and no unprompted speech until wake time. |
| **Pass** | Goal is saved in `/tasks.json` but no unprompted steps or speech occur during quiet hours; pending steps resume after wake time. |

### P4-11 — Performance / latency baseline
Record `[TIMING] STT`, `[TIMING] Groq`, `[TIMING] Time to speech` for 3 turns
(1 hardware, 1 ordinary chat, 1 memory/reminder):

| Metric | Pre-Phase-5 measured | Phase 4 target |
|---|---|---|
| STT | 3313 ms (Sarvam) | lower with Groq Whisper primary |
| LLM | 1459 ms | ~1 call/turn; `[route] device=0/1 search=0/1`, no `<<DEVICES>>` or `<<SEARCH:>>` extra round-trip |
| TTS | 5052 ms (4.48 s audio) | non-blocking playback; "Time to speech" excludes audio duration |
| Build resources | — | RAM 21.4%, Flash 51.6% (`pio run -e esp32-s3-psram`) |

---

## Scorecard

- [ ] P4-01 status deterministic, no LLM call
- [ ] P4-02 direct hardware, no approval
- [ ] P4-03 reserved pin rejected, mic alive
- [ ] P4-04 multi-tag once-only execution
- [ ] P4-05 goal planned & persisted, no same-turn execution
- [ ] P4-06 ticks advance, status matches, no double execution
- [ ] P4-07 reboot mid-goal resumes without re-planning
- [ ] P4-08 `"stop"` / `"new conversation"` clears goals & memory
- [ ] P4-09 Reviewer capped at 2 retries, honest failure
- [ ] P4-10 quiet hours suppress unprompted steps/speech
- [ ] P4-11 timing logged for 3 turn types

## Notes for reading the log
- `[tasks] planning goal` → Planner call (`[llm:planner]`), `/tasks.json` written.
- `[tasks] step ok: TAG` → one autonomous step completed.
- `[tasks] step failed: TAG | ...` → executor reported failure; `[llm:reviewer]` should follow.
- `[tasks] loaded goal ... (N steps, active=1)` → boot restored an unfinished goal.
- `[tasks] goal cleared.` → kill switch removed `/tasks.json`.
- `[route] device=%d search=%d` → deterministic routing in `askRuby()` (Phase 5).
