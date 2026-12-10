// Host driver over dosbox-driver: the native reference machine. The
// configuration is COMPOSED BY THE DRIVER from the same machine knobs the
// guest reads from its settings channel, so the two builds run byte-identical
// configuration by construction.
//
// usage: run-native [--workdir DIR] [--setting NAME=VALUE]... [--formatted-hdd NAME]
//                   [--joysticks] [--boot-drive a|c]
//                   [--rom FILE] [--extra-conf FILE] [--autoexec LINE]...
//                   [--frames N] [--gate] [--verbose]
//                   [--dump-video PREFIX] [--type TEXT] [--savedata-out DIR]
//
// --rom stages the file as "rom" (the frontend's fixed mount name) and routes
// it by extension exactly as the guest does: .hdd seeds the writable disk,
// .conf appends configuration, floppy/disc extensions become imgmount lines.
// --type feeds TEXT as keystrokes once the machine has booted.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <string>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>
#include <ctime>
#include <sys/time.h>

#include "dosbox-driver.h"
#include "exercise-input.h"
#include <keyboard.h>
// the machine's own answer to "which drive is current" (dos_files.cpp); run-native
// links the emulator in-process, so it can ask rather than infer
uint8_t DOS_GetDefaultDrive(void);

// The guest's clock is frozen by miniBox (a constant 2017-05-27 12:44:28 UTC,
// the sandbox epoch); freeze the native build the same way so both machines
// boot from the identical instant. Strong definitions here shadow libc's.
static const time_t kSandboxEpoch = 1495889068;
extern "C" time_t time(time_t *t) { if (t) *t = kSandboxEpoch; return kSandboxEpoch; }
extern "C" int gettimeofday(struct timeval *tv, void *) { if (tv) { tv->tv_sec = kSandboxEpoch; tv->tv_usec = 0; } return 0; }
extern "C" int clock_gettime(clockid_t, struct timespec *ts) { if (ts) { ts->tv_sec = kSandboxEpoch; ts->tv_nsec = 0; } return 0; }

static uint64_t fnv1a(const void *data, size_t len, uint64_t h = 1469598103934665603ULL)
{
	const uint8_t *p = (const uint8_t *)data;
	for (size_t i = 0; i < len; i++) { h ^= p[i]; h *= 1099511628211ULL; }
	return h;
}

static bool readWholeFile(const char *path, std::vector<uint8_t> &out)
{
	FILE *f = fopen(path, "rb");
	if (!f) return false;
	uint8_t chunk[1 << 16];
	size_t got;
	out.clear();
	while ((got = fread(chunk, 1, sizeof chunk, f)) != 0) out.insert(out.end(), chunk, chunk + got);
	bool ok = !ferror(f);
	fclose(f);
	return ok;
}

static bool writeWholeFile(const std::string &path, const void *data, size_t len)
{
	FILE *f = fopen(path.c_str(), "wb");
	if (!f) return false;
	bool ok = len == 0 || fwrite(data, 1, len, f) == len;
	fclose(f);
	return ok;
}

static bool writeTga(const char *path, const uint32_t *bgra, int w, int h)
{
	FILE *f = fopen(path, "wb");
	if (!f) return false;
	uint8_t hdr[18] = {0};
	hdr[2] = 2;
	hdr[12] = w & 0xff; hdr[13] = (w >> 8) & 0xff;
	hdr[14] = h & 0xff; hdr[15] = (h >> 8) & 0xff;
	hdr[16] = 32;
	hdr[17] = 0x20; // top-left origin
	fwrite(hdr, 1, 18, f);
	fwrite(bgra, 4, (size_t)w * h, f);
	fclose(f);
	return true;
}

// ASCII -> KBD_KEYS (the subset --type needs; unshifted only, plus a few)
static KBD_KEYS keyForChar(char c, bool *shift)
{
	*shift = false;
	if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
	else if (c >= 'A' && c <= 'Z') *shift = true;
	switch (c) {
		case 'A': return KBD_a; case 'B': return KBD_b; case 'C': return KBD_c;
		case 'D': return KBD_d; case 'E': return KBD_e; case 'F': return KBD_f;
		case 'G': return KBD_g; case 'H': return KBD_h; case 'I': return KBD_i;
		case 'J': return KBD_j; case 'K': return KBD_k; case 'L': return KBD_l;
		case 'M': return KBD_m; case 'N': return KBD_n; case 'O': return KBD_o;
		case 'P': return KBD_p; case 'Q': return KBD_q; case 'R': return KBD_r;
		case 'S': return KBD_s; case 'T': return KBD_t; case 'U': return KBD_u;
		case 'V': return KBD_v; case 'W': return KBD_w; case 'X': return KBD_x;
		case 'Y': return KBD_y; case 'Z': return KBD_z;
		case '0': return KBD_0; case '1': return KBD_1; case '2': return KBD_2;
		case '3': return KBD_3; case '4': return KBD_4; case '5': return KBD_5;
		case '6': return KBD_6; case '7': return KBD_7; case '8': return KBD_8;
		case '9': return KBD_9;
		case ' ': return KBD_space;
		case '.': return KBD_period;
		case '-': return KBD_minus;
		case '=': return KBD_equals;
		case '>': *shift = true; return KBD_period;
		case ':': *shift = true; return KBD_semicolon;
		case '\\': return KBD_backslash;
		case '\n': return KBD_enter;
		default: return KBD_NONE;
	}
}

int main(int argc, char **argv)
{
	// determinism: the frozen clock renders in one time zone everywhere
	setenv("TZ", "UTC", 1);
	tzset();

	std::vector<std::string> autoexec;
	const char *rom = nullptr;
	const char *extraConfFile = nullptr;
	std::vector<std::string> extraFiles; // NAME=PATH, staged beside the rom
	std::vector<std::string> floppySpecs; // NAME=PATH, project-mode media lists
	std::vector<std::string> cdSpecs;     // (the slot map's twin: name = mount name)
	std::vector<std::pair<long, int>> swapCd; // FRAME:INDEX schedules
	std::vector<std::pair<long, int>> swapFd;
	const char *workdir = "work-native";
	const char *dumpPrefix = nullptr;
	const char *typeText = nullptr;
	const char *savedataOut = nullptr;
	const char *sliceOut = nullptr;
	unsigned long sliceOff = 0, sliceLen = 0;
	long holdPosX = -1, holdPosY = -1; // --mouse-pos: hold the position axes here
	bool printDrive = false; // --print-drive: the current DOS drive when the run ends
	long dumpFrom = 0; // --dump-from N: --dump-video writes only frames >= N
	long nudgeFrame = -1, nudgeBy = 0;  // --mouse-nudge FRAME:WIRE
	long releaseFrame = -1, releasePosX = -1, releasePosY = -1; // --mouse-release FRAME[:X:Y]
	long repressFrame = -1;                                     // --mouse-repress FRAME
	long speedFrame = -1, speedBy = 0;  // --mouse-speed FRAME:PIXELS
	int frames = 600;
	bool gate = false, verbose = false, exercise = false;
	int exerciseMode = EX_MODE_GENERAL;
	const char *formattedHdd = "none";
	DosDrvMachine m;

	for (int i = 1; i < argc; i++) {
		// The general door: any DECLARED setting, by its declared name, exactly
		// as run-wbx takes it - so the gate can drive the two builds with the
		// same words, and so a preset can be resolved into settings the way the
		// frontend's Apply resolves it (tools/preset-args.py).
		if (!strcmp(argv[i], "--setting") && i + 1 < argc) {
			std::string kv = argv[++i];
			size_t eq = kv.find('=');
			if (eq == std::string::npos) { fprintf(stderr, "--setting wants NAME=VALUE\n"); return 2; }
			std::string name = kv.substr(0, eq), value = kv.substr(eq + 1);
			if (!dosdrv_machine_setting(m, name, value)) {
				fprintf(stderr, "--setting %s: no such setting\n", name.c_str());
				return 2;
			}
		}
		else if (!strcmp(argv[i], "--formatted-hdd") && i + 1 < argc) formattedHdd = argv[++i];
		else if (!strcmp(argv[i], "--boot-drive") && i + 1 < argc) m.bootDrive = argv[++i];
		// the ROM-backed devices; the files come in through --extra-file NAME=PATH
		else if (!strcmp(argv[i], "--midi") && i + 1 < argc) m.midiDevice = argv[++i];
		else if (!strcmp(argv[i], "--pc98-font-rom")) m.pc98FontRom = true;
		else if (!strcmp(argv[i], "--pc98-sound-bios")) m.pc98SoundBios = true;
		else if (!strcmp(argv[i], "--ibm-rom-basic")) m.ibmRomBasic = true;
		else if (!strcmp(argv[i], "--vga-bios-rom")) m.vgaBiosRom = true;
		else if (!strcmp(argv[i], "--rom") && i + 1 < argc) rom = argv[++i];
		else if (!strcmp(argv[i], "--extra-conf") && i + 1 < argc) extraConfFile = argv[++i];
		else if (!strcmp(argv[i], "--extra-file") && i + 1 < argc) extraFiles.push_back(argv[++i]);
		else if (!strcmp(argv[i], "--floppy") && i + 1 < argc) floppySpecs.push_back(argv[++i]);
		else if (!strcmp(argv[i], "--cd") && i + 1 < argc) cdSpecs.push_back(argv[++i]);
		else if (!strcmp(argv[i], "--swap-cd") && i + 1 < argc) {
			long fr = 0; int idx = 0;
			if (sscanf(argv[++i], "%ld:%d", &fr, &idx) != 2) { fprintf(stderr, "--swap-cd wants FRAME:INDEX\n"); return 2; }
			swapCd.push_back({ fr, idx });
		}
		else if (!strcmp(argv[i], "--swap-fd") && i + 1 < argc) {
			long fr = 0; int idx = 0;
			if (sscanf(argv[++i], "%ld:%d", &fr, &idx) != 2) { fprintf(stderr, "--swap-fd wants FRAME:INDEX\n"); return 2; }
			swapFd.push_back({ fr, idx });
		}
		else if (!strcmp(argv[i], "--autoexec") && i + 1 < argc) autoexec.push_back(argv[++i]);
		else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--workdir") && i + 1 < argc) workdir = argv[++i];
		else if (!strcmp(argv[i], "--dump-video") && i + 1 < argc) dumpPrefix = argv[++i];
		else if (!strcmp(argv[i], "--type") && i + 1 < argc) typeText = argv[++i];
		else if (!strcmp(argv[i], "--savedata-out") && i + 1 < argc) savedataOut = argv[++i];
		else if (!strcmp(argv[i], "--ram-slice") && i + 3 < argc) {
			sliceOff = strtoul(argv[++i], 0, 0);
			sliceLen = strtoul(argv[++i], 0, 0);
			sliceOut = argv[++i];
		}
		else if (!strcmp(argv[i], "--mouse-pos") && i + 1 < argc) {
			// X:Y on the 0..65535 plane, held for every frame - the absolute
			// position axis with a value somebody can predict by hand
			const char *spec = argv[++i];
			holdPosX = strtol(spec, 0, 0);
			const char *colon = strchr(spec, ':');
			holdPosY = colon != nullptr ? strtol(colon + 1, 0, 0) : holdPosX;
		}
		else if (!strcmp(argv[i], "--mouse-release") && i + 1 < argc) {
			// from this frame Mouse Set Position is let go, and the position
			// axes go to X:Y (the pointer must not follow them there)
			char *end = nullptr;
			releaseFrame = strtol(argv[++i], &end, 0);
			if (end && *end == ':') {
				releasePosX = strtol(end + 1, &end, 0);
				releasePosY = end && *end == ':' ? strtol(end + 1, nullptr, 0) : releasePosX;
			}
		}
		else if (!strcmp(argv[i], "--mouse-repress") && i + 1 < argc) {
			// ...and from this frame it is held again, on the --mouse-pos spot
			repressFrame = strtol(argv[++i], nullptr, 0);
		}
		else if (!strcmp(argv[i], "--mouse-nudge") && i + 1 < argc) {
			// FRAME:WIRE - from FRAME on, the held position moves by WIRE units
			const char *spec = argv[++i];
			nudgeFrame = strtol(spec, 0, 0);
			const char *colon = strchr(spec, ':');
			nudgeBy = colon != nullptr ? strtol(colon + 1, 0, 0) : 0;
		}
		else if (!strcmp(argv[i], "--mouse-speed") && i + 1 < argc) {
			// FRAME:PIXELS - one frame of relative movement, for comparison
			const char *spec = argv[++i];
			speedFrame = strtol(spec, 0, 0);
			const char *colon = strchr(spec, ':');
			speedBy = colon != nullptr ? strtol(colon + 1, 0, 0) : 0;
		}
		else if (!strcmp(argv[i], "--print-drive")) printDrive = true;
		else if (!strcmp(argv[i], "--dump-from") && i + 1 < argc) dumpFrom = atol(argv[++i]);
		else if (!strcmp(argv[i], "--gate")) gate = true;
		else if (!strcmp(argv[i], "--exercise")) exercise = true;
		else if (!strcmp(argv[i], "--exercise-position")) { exercise = true; exerciseMode = EX_MODE_POSITION; }
		else if (!strcmp(argv[i], "--exercise-analog")) { exercise = true; exerciseMode = EX_MODE_ANALOG; }
		else if (!strcmp(argv[i], "--verbose")) verbose = true;
		else if (!strcmp(argv[i], "--joysticks")) { m.joystick1 = true; m.joystick2 = true; }
		else if (!strcmp(argv[i], "--no-joysticks")) { m.joystick1 = false; m.joystick2 = false; }
		else { fprintf(stderr, "unknown arg %s\n", argv[i]); return 2; }
	}

	// ---- stage the work directory and compose the machine -----------------
	// The loaded file lands as "rom" (the frontend's fixed mount name); the
	// configuration comes from dosdrv_compose_conf - the same function the
	// guest runs - and reaches dosbox through the driver's in-memory conf.
	mkdir(workdir, 0777);

	DosDrvConfig cfg;
	cfg.joystick1Enabled = m.joystick1;
	cfg.joystick2Enabled = m.joystick2;

	std::string romExt;
	if (rom) {
		const char *dot = strrchr(rom, '.');
		if (dot) {
			romExt = dot;
			for (char &c : romExt) c = (char)tolower((unsigned char)c);
		}
		std::vector<uint8_t> bytes;
		if (!readWholeFile(rom, bytes)) { fprintf(stderr, "cannot read %s\n", rom); return 1; }
		if (!writeWholeFile(std::string(workdir) + "/rom", bytes.data(), bytes.size())) return 1;
		if (romExt == ".hdd" || romExt == ".hdi") {
			cfg.hddSeedFile = "rom";
			cfg.writableHDDImageSize = (bytes.size() + 511) / 512 * 512;
			m.hddMounted = true;
			cfg.hddIsHdi = m.hddIsHdi = romExt == ".hdi";
		} else if (romExt == ".conf") {
			m.extraConf.assign((const char *)bytes.data(), bytes.size());
		} else {
			m.romExt = romExt;
		}
	}
	for (const std::string &spec : extraFiles) {
		// a cue sheet's referenced track file, extra discs, any named sibling
		auto eq = spec.find('=');
		if (eq == std::string::npos) { fprintf(stderr, "--extra-file wants NAME=PATH\n"); return 2; }
		std::vector<uint8_t> bytes;
		if (!readWholeFile(spec.substr(eq + 1).c_str(), bytes)) { fprintf(stderr, "cannot read %s\n", spec.c_str()); return 1; }
		if (!writeWholeFile(std::string(workdir) + "/" + spec.substr(0, eq), bytes.data(), bytes.size())) return 1;
	}
	// project-mode media lists: staged under their canonical names, list
	// order = swap order, exactly what the guest builds from the slot map
	auto stageMedia = [&](const std::vector<std::string> &specs, std::vector<std::string> &into) -> int {
		for (const std::string &spec : specs) {
			auto eq = spec.find('=');
			if (eq == std::string::npos) { fprintf(stderr, "--floppy/--cd want NAME=PATH\n"); return 2; }
			std::vector<uint8_t> bytes;
			if (!readWholeFile(spec.substr(eq + 1).c_str(), bytes)) { fprintf(stderr, "cannot read %s\n", spec.c_str()); return 1; }
			if (!writeWholeFile(std::string(workdir) + "/" + spec.substr(0, eq), bytes.data(), bytes.size())) return 1;
			into.push_back(spec.substr(0, eq));
		}
		return 0;
	};
	if (stageMedia(floppySpecs, m.floppyImages) != 0) return 1;
	if (stageMedia(cdSpecs, m.cdImages) != 0) return 1;
	// extra swappable images staged as rom2..romN, same probe the guest runs
	for (int i = 2; i <= 8; i++) {
		struct stat st;
		std::string name = std::string(workdir) + "/rom" + std::to_string(i);
		if (stat(name.c_str(), &st) != 0) break;
		m.extraImageCount++;
	}
	if (!m.hddMounted && strcmp(formattedHdd, "none") != 0) {
		const uint8_t *zst = nullptr;
		size_t zstLen = 0;
		uint64_t size = dosdrv_formatted_disk(formattedHdd, &zst, &zstLen);
		if (size == 0) { fprintf(stderr, "unknown formatted disk '%s'\n", formattedHdd); return 2; }
		cfg.hddSeedZst = zst;
		cfg.hddSeedZstLen = zstLen;
		cfg.writableHDDImageSize = size;
		m.hddMounted = true;
	}
	if (extraConfFile) {
		std::vector<uint8_t> bytes;
		if (!readWholeFile(extraConfFile, bytes)) { fprintf(stderr, "cannot read %s\n", extraConfFile); return 1; }
		m.extraConf.append((const char *)bytes.data(), bytes.size());
	}
	for (const std::string &line : autoexec) {
		m.extraConf += "\n[autoexec]\n" + line + "\n";
	}
	cfg.confText = dosdrv_compose_conf(m);
	cfg.chimeraMouseDisk = dosdrv_mouse_disk_wanted(m);
	if (getenv("DOSDRV_PRINT_CONF")) fputs(cfg.confText.c_str(), stderr);
	if (chdir(workdir) != 0) { fprintf(stderr, "cannot enter %s\n", workdir); return 1; }

	// ---- boot -------------------------------------------------------------
	std::string err;
	if (!dosdrv_boot(cfg, &err)) {
		fprintf(stderr, "boot failed: %s\n", err.c_str());
		return 1;
	}

	// ---- frames -----------------------------------------------------------
	uint64_t gateV = 0, gateA = 0;
	size_t typePos = 0;
	int typePhase = 0; // interleave press / release frames
	ExLevels prevEx = exercise_levels_mode(0, exerciseMode);
	for (int i = 0; i < frames; i++) {
		DosDrvInput in;
		// the frame slice follows the machine's reported refresh, exactly as
		// the guest adapter does - the digests must line up frame for frame
		{
			int rn = 0, rd = 0;
			dosdrv_refresh_rate(&rn, &rd);
			if (rn > 0 && rd > 0) { in.framerateNumerator = rn; in.framerateDenominator = rd; }
		}
		// --type: one keystroke every 4 frames, starting after 2 seconds
		if (typeText && i >= 140 && typeText[typePos] != '\0') {
			bool shift = false;
			KBD_KEYS k = keyForChar(typeText[typePos], &shift);
			if (typePhase < 2) { // held for 2 frames, released for 2
				if (k != KBD_NONE) in.keys[k] = 1;
				if (shift) in.keys[KBD_leftshift] = 1;
			}
			if (++typePhase == 4) { typePhase = 0; typePos++; }
		}
		for (const auto &sc : swapCd) {
			if (sc.first == i) in.insertCDROM = sc.second;
		}
		for (const auto &sf : swapFd) {
			if (sf.first == i) in.insertFloppyDisk = sf.second;
		}
		if (exercise) {
			// the shared deterministic pattern; levels become the driver's
			// edges here, exactly as the guest adapter converts them
			ExLevels ex = exercise_levels_mode(i, exerciseMode);
			in.mouse.posX = ex.posX;
			in.mouse.posY = ex.posY;
			in.mouse.speedX = ex.spdX;
			in.mouse.speedY = ex.spdY;
			in.mouse.leftPressed = ex.mouseL && !prevEx.mouseL;
			in.mouse.leftReleased = !ex.mouseL && prevEx.mouseL;
			in.mouse.rightPressed = ex.mouseR && !prevEx.mouseR;
			in.mouse.rightReleased = !ex.mouseR && prevEx.mouseR;
			in.mouse.setPosition = ex.mouseSet != 0;
			in.joy1.up = ex.joyUp != 0;
			in.joy1.down = ex.joyDown != 0;
			in.joy1.left = ex.joyLeft != 0;
			in.joy1.right = ex.joyRight != 0;
			in.joy1.button1 = ex.joyB1 != 0;
			in.joy1.button2 = ex.joyB2 != 0;
			// the axes as the guest adapter stores them (SetAxis 4-7): the
			// offset from the centre
			in.joy1.x = (int16_t)(ex.joy1X - 32768);
			in.joy1.y = (int16_t)(ex.joy1Y - 32768);
			in.joy2.x = (int16_t)(ex.joy2X - 32768);
			in.joy2.y = (int16_t)(ex.joy2Y - 32768);
			prevEx = ex;
		}
		if (holdPosX >= 0) {
			// --mouse-pos: the position, with Mouse Set Position held - unless
			// --mouse-release says from which frame it is let go
			in.mouse.posX = (int32_t)holdPosX;
			in.mouse.posY = (int32_t)holdPosY;
			const bool again = repressFrame >= 0 && i >= repressFrame;
			in.mouse.setPosition = releaseFrame < 0 || i < releaseFrame || again;
			if (releaseFrame >= 0 && i >= releaseFrame && releasePosX >= 0 && !again) {
				// ...and the axes go somewhere else, as untouched cells do
				in.mouse.posX = (int32_t)releasePosX;
				in.mouse.posY = (int32_t)releasePosY;
			}
		}
		if (nudgeFrame >= 0 && i >= nudgeFrame) in.mouse.posX += (int32_t)nudgeBy;
		if (speedFrame >= 0 && i == speedFrame) in.mouse.speedX = (int32_t)speedBy;
		dosdrv_frame(in);

		int w = 0, h = 0, nsamp = 0;
		const uint32_t *video = dosdrv_video(&w, &h);
		const int16_t *audio = dosdrv_audio(&nsamp);
		if (gate) {
			if (video) gateV = fnv1a(video, (size_t)w * h * 4, gateV ? gateV : 1469598103934665603ULL);
			gateA = fnv1a(audio, (size_t)nsamp * 4, gateA ? gateA : 1469598103934665603ULL);
		} else if (verbose) {
			printf("frame=%d w=%d h=%d video=%016llx audio=%016llx samples=%d ticks=%u\n",
				i, w, h,
				(unsigned long long)(video ? fnv1a(video, (size_t)w * h * 4) : 0),
				(unsigned long long)fnv1a(audio, (size_t)nsamp * 4), nsamp,
				dosdrv_last_frame_ticks());
		}
		if (dumpPrefix && video && i >= dumpFrom) {
			char path[1024];
			snprintf(path, sizeof path, "%s%05d.tga", dumpPrefix, i);
			writeTga(path, video, w, h);
		}
	}

	if (gate) {
		printf("frames=%d\n", frames);
		printf("videoHash=%016llx\n", (unsigned long long)gateV);
		printf("audioHash=%016llx\n", (unsigned long long)gateA);
		for (int i = 0;; i++) {
			const char *dn; uint8_t *dd; uint64_t ds; bool dw;
			if (!dosdrv_domain(i, &dn, &dd, &ds, &dw)) break;
			printf("domain[%s]=%016llx\n", dn, (unsigned long long)fnv1a(dd, ds));
		}
	}
	if (printDrive) printf("drive=%c\n", 'A' + DOS_GetDefaultDrive());
	if (sliceOut) {
		// domain 0 is Conventional Memory - the frontend witness compares this
		const char *dn; uint8_t *dd; uint64_t ds; bool dw;
		if (dosdrv_domain(0, &dn, &dd, &ds, &dw) && sliceOff + sliceLen <= ds) {
			if (!writeWholeFile(sliceOut, dd + sliceOff, sliceLen)) return 1;
		} else {
			fprintf(stderr, "ram slice out of range\n");
			return 1;
		}
	}

	if (savedataOut) {
		// the savedata export, flattened for the gate to diff: one file,
		// the whole writable disk image
		if (dosdrv_hdd_size() != 0) {
			mkdir(savedataOut, 0777);
			std::string path = std::string(savedataOut) + "/HardDiskDrive.img";
			// streamed, exactly as the guest ABI's ReadSaveDataFile serves
			// it: the disk has no contiguous buffer to write out
			FILE *out = fopen(path.c_str(), "wb");
			if (out == nullptr) { fprintf(stderr, "could not write %s\n", path.c_str()); return 1; }
			std::vector<uint8_t> win(256 * 1024);
			bool ok = true;
			for (uint64_t off = 0; off < dosdrv_hdd_size() && ok; ) {
				size_t take = (size_t)std::min<uint64_t>(win.size(), dosdrv_hdd_size() - off);
				ok = dosdrv_hdd_read(off, win.data(), take)
					&& fwrite(win.data(), 1, take, out) == take;
				off += take;
			}
			fclose(out);
			if (!ok) { fprintf(stderr, "could not write %s\n", path.c_str()); return 1; }
			printf("savedata=1\n");
		} else {
			printf("savedata=0\n");
		}
	}

	int rn = 0, rd = 0;
	dosdrv_refresh_rate(&rn, &rd);
	printf("refresh=%d/%d ticks=%u\n", rn, rd, dosdrv_ticks_elapsed());
	return 0;
}
