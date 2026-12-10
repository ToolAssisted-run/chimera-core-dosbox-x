/* The deterministic mouse + joystick exercise pattern, shared VERBATIM by
 * run-native (which feeds the driver's input struct) and run-wbx (which
 * drives the guest's SetAxis/SetButton exports) - the gate compares the two
 * machines frame for frame, so the pattern must be one function.
 *
 * Levels, not edges: the guest adapter converts mouse-button levels to the
 * press/release events the driver wants, and the native runner does the same
 * conversion locally. Starts late enough that the gate's typed command has
 * finished (typing begins at frame 140; commands are short). */
#ifndef WBX_EXERCISE_INPUT_H
#define WBX_EXERCISE_INPUT_H

#include <stdint.h>

#define EX_START_FRAME 300

/* the config's button index blocks (gen-config.py's order) */
#define EX_BTN_JOY1 0 /* up down left right b1 b2 */
#define EX_BTN_JOY2 6
#define EX_BTN_MOUSE 12 /* left middle right, set position */
#define EX_BTN_SWAP 16  /* prevFD nextFD swapFD prevCD nextCD swapCD */
#define EX_BTN_KEYS 22  /* KBD_KEYS 1..102 */

typedef struct {
	int32_t posX, posY, spdX, spdY;
	int32_t joy1X, joy1Y, joy2X, joy2Y; /* the sticks' axes, 0..65535 (32768 the centre) */
	uint8_t mouseL, mouseR;
	uint8_t mouseSet; /* Mouse Set Position: the position applies while it is held */
	uint8_t joyUp, joyDown, joyLeft, joyRight, joyB1, joyB2;
} ExLevels;

/* positionOnly: the mouse is driven by Mouse Position alone - Mouse Set
 * Position held throughout, both speeds at zero - which moves it by how far
 * the position moved (issue #61). Before that was ported this pattern moved
 * nothing, and the gate's differential against a quiet run is what says so.
 * In the general pattern the button is held for 64 frames and let go for 64,
 * so both rules run: the position while it is held, the speeds while not.
 *
 * The position plane is 0..65535 across the guest's screen, whatever mode it
 * is in - the one convention every core uses for an absolute point. It used to
 * be 0..800 by 0..600 here, which was neither the plane the config declared
 * (2560x2048) nor the one the driver divided by, and feeding only the bottom
 * third of the declared range is why the gate never noticed they disagreed. */
#define EX_MODE_GENERAL 0
#define EX_MODE_POSITION 1 /* the mouse's position alone (positionOnly) */
#define EX_MODE_ANALOG 2   /* the sticks' axes alone */

static inline ExLevels exercise_levels_mode(long frame, int mode)
{
	const int positionOnly = mode == EX_MODE_POSITION;
	ExLevels e;
	e.posX = 32768; e.posY = 32768; e.spdX = 0; e.spdY = 0; /* the declared neutral: the middle of the screen */
	e.joy1X = 32768; e.joy1Y = 32768; e.joy2X = 32768; e.joy2Y = 32768; /* the sticks' centre */
	e.mouseL = 0; e.mouseR = 0; e.mouseSet = 0;
	e.joyUp = 0; e.joyDown = 0; e.joyLeft = 0; e.joyRight = 0;
	e.joyB1 = 0; e.joyB2 = 0;
	if (frame < EX_START_FRAME) return e;

	uint64_t x = (uint64_t)frame * 6364136223846793005ULL + 1442695040888963407ULL;
	x ^= x >> 33;
	e.spdX = (int32_t)(x % 21) - 10;
	e.spdY = (int32_t)((x >> 8) % 21) - 10;
	e.posX = (int32_t)((x >> 16) % 65536);
	e.posY = (int32_t)((x >> 24) % 65536);
	e.mouseL = (uint8_t)((frame >> 4) & 1);
	e.mouseR = (uint8_t)((frame >> 5) & 1);
	e.mouseSet = (uint8_t)((frame >> 6) & 1);
	e.joyUp = (uint8_t)((frame >> 2) & 1);
	e.joyLeft = (uint8_t)((frame >> 3) & 1);
	e.joyB1 = (uint8_t)((frame >> 3) & 1);
	e.joyB2 = (uint8_t)((frame >> 4) & 1);
	if (positionOnly) {
		/* NOTHING but the position: a button or a stick would change the
		 * screen by itself, and then the differential against a quiet run
		 * would pass without the mouse ever moving. A new spot every 8 frames,
		 * far enough apart to show on screen. */
		const uint64_t step = (uint64_t)(frame / 8) * 6364136223846793005ULL + 1442695040888963407ULL;
		e.mouseL = 0; e.mouseR = 0;
		e.joyUp = 0; e.joyDown = 0; e.joyLeft = 0; e.joyRight = 0;
		e.joyB1 = 0; e.joyB2 = 0;
		e.spdX = 0;
		e.spdY = 0;
		e.mouseSet = 1;
		e.posX = (int32_t)((step >> 16) % 65536);
		e.posY = (int32_t)((step >> 32) % 65536);
	}
	if (mode == EX_MODE_ANALOG) {
		/* NOTHING but the sticks' four axes, a new position every 8 frames
		 * over the whole range: the digital directions would move the stick
		 * to its ends by themselves, and the buttons would change the screen
		 * without the axes. The mouse stays at the declared neutral. */
		const uint64_t step = (uint64_t)(frame / 8) * 2862933555777941757ULL + 3037000493ULL;
		e.posX = 32768; e.posY = 32768; e.spdX = 0; e.spdY = 0;
		e.mouseL = 0; e.mouseR = 0; e.mouseSet = 0;
		e.joyUp = 0; e.joyDown = 0; e.joyLeft = 0; e.joyRight = 0;
		e.joyB1 = 0; e.joyB2 = 0;
		e.joy1X = (int32_t)((step >> 8) % 65536);
		e.joy1Y = (int32_t)((step >> 24) % 65536);
		e.joy2X = (int32_t)((step >> 40) % 65536);
		e.joy2Y = (int32_t)((step >> 48) % 65536);
	}
	return e;
}

static inline ExLevels exercise_levels(long frame) { return exercise_levels_mode(frame, 0); }

#endif
