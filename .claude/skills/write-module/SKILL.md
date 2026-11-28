---
name: write-module
description: Write a bare-metal STM32F446RE program or driver module in this repo (programs/<name>.c, programs/<name>/, lib/core/*.c, lib/devices/*.c), built one command at a time with Purushoth. Use when Purushoth asks to write, build or add a program, peripheral driver or module, or pastes a "what to do next" brief from another chat (steps like clock, pin, configure, enable, plus gotchas). Covers the discuss, lookup, write, check-understanding and report loop.
---

# Write a module

**Claude writes the code; Purushoth learns by following it, questioning it and testing it.** A program is built with them in small steps, never delivered whole. The aim is that they understand each piece, and that mistakes are caught while there is little code to search. Do not hand back hints or ask them to look up registers, unless they say "review" or "I'll write it".

## Two stops before and during the code

**First: talk it through, no code.** In plain terms (follow `.claude/skills/explain-hardware/SKILL.md`):

- what the program will do, and why it comes next;
- the picture: what the hardware does by itself and what the code does;
- what could go wrong (late, lost, shared or half-written data);
- the list of steps, normally one command each, in build order. The first step is the smallest thing that can be tested on the board.

Then stop. Write code only after they agree.

**Then: one step at a time.** For each step:

1. Say in a few lines what this step adds and what its command does.
2. Look up, write and build only this step (the work loop below).
3. Explain the new code briefly: the lines that matter, not every line.
4. Say what to run and what to look for. For an experiment, ask for their prediction before giving the result away.
5. Check understanding with **one** short question that needs reasoning, not recall. Then stop.

Start the next step only after they confirm: their doubts are cleared and, where the step can be run, their output matches. Never write ahead. If they get it wrong, explain that point another way before moving on.

**Keep every turn short.** One idea, the few facts it needs, one question. Longer detail waits until they ask.

A small fix to existing code needs no step plan. If they ask for a whole program at once, do that for that program only.

## A brief from another chat

If they bring one, it is the input to the talk-through.

- Follow its step order (typically: clock, pin, configure, enable). Do not re-plan.
- Treat its **numbers and names as unchecked**. Compute what they give (for example PSC = 15 and ARR = 999 at 16 MHz gives a 1 MHz tick and a 1 kHz period) and say so.
- Check the **repo facts** it states against the repo before using them: where a file lives (`cli.c` is in `lib/core/`, not in a program folder), which programs exist, table and page numbers (the datasheet AF table is Table 11; the brief may say Table 10), pin and AF choices. The other chat cannot see the repo and goes stale.
- If the brief is wrong or incomplete, say what you changed and why. Do not silently fix it.
- The brief's "check it with you after" step is replaced by the check after each step.

## Work loop (run it for each step)

1. **List the registers** this step touches.
2. **Look each up in the SVD** (`svd/stm32f446re.svd`, absolute path; check the device name is `STM32F446`). Use the exact register and field names. Never write an address or bit position from memory.
3. **Read the manual section** for the sequence and the preconditions (RM0390 for ST peripherals, PM0214 for core peripherals; index in `docs/contents.md`, then `pdf-mcp`). Look for: write-only-while-disabled fields, preload and update-event rules, enable ordering, flags that clear on read.
4. **Write the code** in the repo style (below).
5. **Build** with `make <name>`, and also at `-O2` if the module has timing or volatile concerns.
6. **Verify on hardware.** Purushoth flashes, runs the step and pastes the serial output; do not flash for them unless asked. If asked to check with the embedded debugger, read the key registers back and compare with what the code intended. Host-test pure logic (rings, formatting, parsing) off the board.
7. **Report** each step briefly: what was checked in the manual (give pages or sections), whether it builds, what was **not** verified, and where it differs from the plan or brief and why.

After the last step is verified: update the vault note and the hub. Commit only when asked.

## Repo style (see `programs/uart_cli/` and `lib/core/`)

- Small `main`: init calls, then the loop. Details live in named functions (`xxx_init`, `xxx_set`).
- Reusable code goes in `lib/core/<name>.c` (peripheral drivers and helpers) or `lib/devices/<name>.c` (off-board parts), each with its `.h`. Keep a one-off program in one file until a second program needs the code.
- The header comment states the **contract**: who produces and consumes, what the interrupt does and when it is armed, units, limits.
- Every number is a named constant (`UART_BRR`, `PA5_AF_TIM2_CH1`) with the arithmetic in a short header comment when the value is derived.
- Use the CMSIS macros and field names from the device header, not hex masks.
- **Comment the why, not the what.** Keep: ordering reasons, preload and update-event rules, ownership of shared state, hardware quirks, manual references (`RM0390 17.4.7`). Delete: narration of what a line does when the macro name already says it.

## Do not

- Do not guess a register name or bit; look it up.
- Do not claim the code works on the board unless it was flashed and observed. Say "builds" when it only builds.
- Do not leave a verification gap unmentioned.
