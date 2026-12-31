/**
 * File: chandler.c
 * Author: Diego Parrilla Santamaría
 * Date: November 2023-April 2025
 * Copyright: 2023 2025 - GOODDATA LABS SL
 * Description: Command Handler for the SidecarTridge protocol
 */

#include "chandler.h"

#include <stdlib.h>
#include <string.h>

#include "commemul.h"
#include "debugcap.h"
#include "emul.h"

static TransmissionProtocol pendingProtocol;
static bool protocolPending = false;

// The last command run and the answer it got. A send that timed out on the ST
// is sent again with the same token, since the seed only moves when the RP
// answers; by then the RP may have run the first copy, and the ST taken that
// answer and gone on. Running the second copy as well raced the ST. A command
// identical to the last one run, token included, is answered again instead.
// Only what tells two commands apart is kept, not a 2 KB copy of the frame:
// the token repeats only on a resend, and the checksum covers the payload.
static struct {
  uint16_t command_id;
  uint16_t payload_size;
  uint16_t final_checksum;
  uint32_t token;
} lastRun;
static bool lastRunValid = false;
static uint64_t lastRunAnswer = 0;
// A command queued over SWD (debug builds) carries whatever token was typed:
// two the same in a row are two commands.
static bool pendingInjected = false;

// Diagnostics for the ST's synchronous handshake, read over SWD by symbol so
// a release build can be measured. chandlerDropped counts
// commands thrown away because another was still pending; chandlerRepeated
// counts commands carrying the token of the command before them, which is what
// the ST's retry after a timeout looks like.
uint32_t chandlerHandled = 0;
uint32_t chandlerDropped = 0;
uint32_t chandlerRepeated = 0;
// Where the time of a command goes: chandlerBusyUs is what this side spends
// handling one (the SD write included), chandlerGapUs the time from answering
// one command to seeing the next, which is the ST's turnaround.
uint32_t chandlerBusyUs = 0;
uint32_t chandlerGapUs = 0;
uint32_t chandlerMaxGapUs = 0;
uint32_t chandlerMaxBusyUs = 0;
// Of that gap, how long the ST takes to touch the command window at all after
// being answered: its spin-wait polls the shared block ($FA2804), which is not
// this space, so no sample arrives until it starts sending the next command.
uint32_t chandlerQuietUs = 0;
uint32_t chandlerMaxQuietUs = 0;
// How many main-loop passes a frame spans between its first sample and its
// last, and how long this side spends draining the sample ring: tells a slow
// sender apart from slow polling on our part.
uint32_t chandlerFramePolls = 0;
uint32_t chandlerChecksumErrors = 0;
uint32_t chandlerPollUs = 0;
static volatile bool chandlerFrameInFlight = false;
static volatile bool chandlerAwaitingFirstSample = false;
static uint32_t chandlerLastToken = 0;
static uint32_t chandlerAnsweredAtUs = 0;

static uint32_t incrementalCmdCount = 0;

// Address of the random-token reply slot (chandler_loop publishes the
// 64-bit { incrementalCmdCount | randomToken } value here so the m68k's
// send_sync poll wakes up).
static uintptr_t memoryRandomTokenAddress = 0;

// Head of the callback list and current count (capped at
// CHANDLER_MAX_CALLBACKS).
static CommandCallbackNode *callbackListHead = NULL;
static unsigned int callbackListCount = 0;

static inline void __not_in_flash_func(chandler_clear_pending_protocol)(void) {
  pendingProtocol.command_id = 0;
  pendingProtocol.payload_size = 0;
  pendingProtocol.bytes_read = 0;
  pendingProtocol.final_checksum = 0;
  protocolPending = false;
  pendingInjected = false;
}

static inline bool __not_in_flash_func(chandler_pending_is_last_run)(void) {
  if (!lastRunValid || pendingInjected) {
    return false;
  }
  return (lastRun.command_id == pendingProtocol.command_id) &&
         (lastRun.payload_size == pendingProtocol.payload_size) &&
         (lastRun.final_checksum == pendingProtocol.final_checksum) &&
         (lastRun.token == TPROTO_GET_RANDOM_TOKEN(pendingProtocol.payload));
}

static inline bool __not_in_flash_func(chandler_protocol_matches_pending)(
    const TransmissionProtocol *protocol, uint16_t size) {
  if (!protocolPending) {
    return false;
  }

  if ((pendingProtocol.command_id != protocol->command_id) ||
      (pendingProtocol.payload_size != protocol->payload_size) ||
      (pendingProtocol.final_checksum != protocol->final_checksum)) {
    return false;
  }

  return memcmp(pendingProtocol.payload, protocol->payload, size) == 0;
}

void __not_in_flash_func(chandler_init)() {
  DPRINTF("Initializing Command Handler...\n");

  uintptr_t shared_base = (uintptr_t)&__rom_in_ram_start__;
  memoryRandomTokenAddress = shared_base + CHANDLER_RANDOM_TOKEN_OFFSET;

  // Seed the random-token slots with non-zero values before the first
  // m68k command runs. send_sync_command_to_sidecart reads
  // RANDOM_TOKEN_SEED_ADDR to derive its request token; on a cold boot
  // that slot would otherwise be whatever the RP RAM happened to contain.
  uint64_t boot_us = time_us_64();
  uint32_t seed = (uint32_t)(boot_us ^ (boot_us >> 32));
  if (seed == 0) {
    seed = 0xA1F0C0DEu;
  }
  TPROTO_SET_RANDOM_TOKEN(memoryRandomTokenAddress, seed);
  TPROTO_SET_RANDOM_TOKEN(shared_base + CHANDLER_RANDOM_TOKEN_SEED_OFFSET,
                          seed ^ 0xDEADBEEFu);

  // Zero the reserved 4-byte slot so apps can rely on a known initial
  // value if the framework later claims it for something concrete.
  *((volatile uint32_t *)(shared_base + CHANDLER_RESERVED_OFFSET)) = 0;

  chandler_clear_pending_protocol();
  lastRunValid = false;
}

/**
 * @brief Register a callback
 *
 * Adds the callback to the linked list of callbacks.
 *
 * @param cb The callback function to register.
 */
void __not_in_flash_func(chandler_addCB)(CommandCallback cb) {
  if (!cb) return;
  if (callbackListCount >= CHANDLER_MAX_CALLBACKS) {
    DPRINTF("chandler_addCB: callback list full (cap=%u), refusing %p\n",
            (unsigned)CHANDLER_MAX_CALLBACKS, (void *)cb);
    return;
  }
  // Reject duplicates so accidental double-registration doesn't double-
  // dispatch every command (and doesn't waste a slot).
  for (CommandCallbackNode *cur = callbackListHead; cur; cur = cur->next) {
    if (cur->cb == cb) {
      DPRINTF("chandler_addCB: %p already registered, ignoring\n",
              (void *)cb);
      return;
    }
  }
  CommandCallbackNode *node = malloc(sizeof(*node));
  if (!node) {
    // Registration happens at boot, so this would leave a whole feature
    // (GEMDRIVE, the Runner) unreachable; say so instead of failing silently.
    DPRINTF("chandler_addCB: out of memory, %p not registered\n", (void *)cb);
    return;
  }
  node->cb = cb;
  node->next = NULL;
  if (!callbackListHead) {
    callbackListHead = node;
  } else {
    CommandCallbackNode *cur = callbackListHead;
    while (cur->next) cur = cur->next;
    cur->next = node;
  }
  callbackListCount++;
}

static inline void __not_in_flash_func(handle_protocol_command)(
    const TransmissionProtocol *protocol) {
  uint16_t size = tprotocol_clamp_payload_size(protocol->payload_size);

  if (protocolPending) {
    chandlerDropped++;
    if (!chandler_protocol_matches_pending(protocol, size)) {
      DPRINTF("Ignoring protocol %04x (%u bytes) while %04x is pending\n",
              protocol->command_id, protocol->payload_size,
              pendingProtocol.command_id);
    }
    return;
  }

  tprotocol_copy_safely(&pendingProtocol, protocol);
  protocolPending = true;
}

#if defined(_DEBUG) && (_DEBUG != 0)
bool chandler_injectProtocol(uint16_t commandId, const uint16_t *payload,
                             uint16_t payloadSize) {
  if (protocolPending) {
    return false;
  }
  uint16_t size = tprotocol_clamp_payload_size(payloadSize);
  pendingProtocol.command_id = commandId;
  pendingProtocol.payload_size = size;
  pendingProtocol.bytes_read = size;
  pendingProtocol.final_checksum = 0;
  memset(pendingProtocol.payload, 0, sizeof(pendingProtocol.payload));
  memcpy(pendingProtocol.payload, payload, (size + 1u) & ~1u);
  protocolPending = true;
  pendingInjected = true;
  DPRINTF("Injected command %04x (%u bytes)\n", commandId, size);
  return true;
}
#endif

static inline void __not_in_flash_func(handle_protocol_checksum_error)(
    const TransmissionProtocol *protocol) {
  chandlerChecksumErrors++;
  DPRINTF(
      "Checksum error detected (CommandID=%x, Size=%x, Bytes Read=%x, "
      "Chksum=%x, RTOKEN=%x)\n",
      protocol->command_id, protocol->payload_size, protocol->bytes_read,
      protocol->final_checksum, TPROTO_GET_RANDOM_TOKEN(protocol->payload));
}

static inline void __not_in_flash_func(chandler_consume_rom3_sample)(
    uint16_t sample) {
  if (chandlerAwaitingFirstSample) {
    chandlerAwaitingFirstSample = false;
    chandlerFrameInFlight = true;
    uint32_t quiet = (uint32_t)time_us_32() - chandlerAnsweredAtUs;
    chandlerQuietUs += quiet;
    if (quiet > chandlerMaxQuietUs) chandlerMaxQuietUs = quiet;
  }
  // Consumer 2: debug-byte filter. External programs emit one byte
  // c per cartridge cycle, by reading at $FBFC00 + 2 * c (bit 0 of
  // the address says nothing: a Mega STE with its cache on and a
  // 68030 read whole words, and it always arrives as 0), or in the
  // older form, $FBFF00 + c, which loses bit 0 of c there. A command
  // frame's own words reach this point too, and any of them whose
  // m68k value has $7C, $7D or $7F in its high byte looks like a
  // debug byte here (a file written through
  // GEMDRIVE leaked one stray byte per 256 of a $7F-rich pattern),
  // so a sample is only a debug byte while the parser is between
  // frames: waiting for a header, or past its resync gap.
  // Pre-firmware-mode emits get dropped at the handler so menu-mode
  // activity never pollutes the diagnostic stream.
  const bool evenForm = (sample & 0xFE00u) == 0xFC00u;
  if (evenForm || (sample & 0xFF00u) == 0xFF00u) {
    bool betweenFrames =
        (tprotocol_nextTPstep == HEADER_DETECTION) ||
        ((uint32_t)(timer_hw->timerawl - tprotocol_last_header_found) >
         PROTOCOL_READ_RESTART_MICROSECONDS);
    if (betweenFrames && emul_isFirmwareMode()) {
      debugcap_emit((uint8_t)(evenForm ? sample >> 1 : sample));
    }
  }

  // Consumer 1: existing TPROTOCOL frame parser.
  uint16_t addr_lsb = (uint16_t)(sample ^ CHANDLER_ADDRESS_HIGH_BIT);

  tprotocol_parse(addr_lsb, handle_protocol_command,
                  handle_protocol_checksum_error);
}

// Invoke this function to process the commands from the active loop in the
// main function
void __not_in_flash_func(chandler_loop)() {
  uint32_t pollStartUs = (uint32_t)time_us_32();
  bool frameWasInFlight = chandlerFrameInFlight;
  commemul_poll(chandler_consume_rom3_sample);
  chandlerPollUs += (uint32_t)time_us_32() - pollStartUs;
  if (frameWasInFlight || chandlerFrameInFlight) {
    chandlerFramePolls++;
  }

  if (!protocolPending) {
    // No command to process
    return;
  }

  uint32_t startedAtUs = (uint32_t)time_us_32();
  if (chandlerAnsweredAtUs != 0) {
    uint32_t gap = startedAtUs - chandlerAnsweredAtUs;
    chandlerGapUs += gap;
    if (gap > chandlerMaxGapUs) chandlerMaxGapUs = gap;
  }

  // Shared by all commands
  // Read the random token from the command and increment the payload
  // pointer to the first parameter available in the payload
  uint32_t randomToken = TPROTO_GET_RANDOM_TOKEN(pendingProtocol.payload);
  uint16_t *payloadPtr = (uint16_t *)pendingProtocol.payload;
  uint16_t commandId = pendingProtocol.command_id;
  if ((commandId == 0) && (pendingProtocol.payload_size == 0) &&
      (pendingProtocol.final_checksum == 0)) {
    // Invalid command, clear the pending slot and return
    DPRINTF("Invalid command received. Ignoring.\n");
    chandler_clear_pending_protocol();
    return;
  }

  if (chandler_pending_is_last_run()) {
    DPRINTF("Command %04x sent again (token %08lX): answered, not run\n",
            commandId, (unsigned long)randomToken);
    chandlerRepeated++;
    chandlerFrameInFlight = false;
    chandlerAnsweredAtUs = (uint32_t)time_us_32();
    chandlerAwaitingFirstSample = true;
    TPROTO_SET_RANDOM_TOKEN64(memoryRandomTokenAddress, lastRunAnswer);
    chandler_clear_pending_protocol();
    return;
  }
  // As it came, before a handler can change it.
  lastRunValid = false;
  if (!pendingInjected) {
    lastRun.command_id = pendingProtocol.command_id;
    lastRun.payload_size = pendingProtocol.payload_size;
    lastRun.final_checksum = pendingProtocol.final_checksum;
    lastRun.token = randomToken;
  }

  // Jump the random token
  TPROTO_NEXT32_PAYLOAD_PTR(payloadPtr);

  for (CommandCallbackNode *cur = callbackListHead; cur; cur = cur->next) {
    if (cur->cb) cur->cb(&pendingProtocol, payloadPtr);
  }

  chandlerFrameInFlight = false;
  uint32_t busy = (uint32_t)time_us_32() - startedAtUs;
  chandlerBusyUs += busy;
  if (busy > chandlerMaxBusyUs) chandlerMaxBusyUs = busy;
  chandlerAnsweredAtUs = (uint32_t)time_us_32();
  chandlerAwaitingFirstSample = true;

  chandlerHandled++;
  if (randomToken == chandlerLastToken) {
    chandlerRepeated++;
  }
  chandlerLastToken = randomToken;

  incrementalCmdCount++;
  lastRunAnswer = (((uint64_t)incrementalCmdCount) << 32) | randomToken;
  TPROTO_SET_RANDOM_TOKEN64(memoryRandomTokenAddress, lastRunAnswer);
  lastRunValid = !pendingInjected;

  chandler_clear_pending_protocol();
}
