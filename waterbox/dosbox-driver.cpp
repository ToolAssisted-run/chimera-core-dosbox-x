// See dosbox-driver.h. This is the author's BizHawk bizhawk.cpp carried over:
// the mechanisms (coroutine slicing, virtual clock, memory-file HDD, per-frame
// input injection) are unchanged; the ECL_EXPORT surface became the dosdrv_*
// API so the native reference build and the guest share every line.
#include "dosbox-driver.h"
#ifdef CHIMERA_GUEST
#include <emulibc.h>
#else
#define ECL_INVISIBLE // the native reference has no savestates
#endif

#include <libco.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <jaffarCommon/file.hpp>

#include "sparse-disk.h"

#include "dosbox_conf_assets.h" // generated: base conf + formatted disk heads + fonts
#include <zstd.h>

// DOSBox-X internals (include paths per sources.mk)
#include <config.h>
#include <sdlmain.h>
#include <render.h>
#include <keyboard.h>
#include <mixer.h>
#include <joystick.h>
#include <mouse.h>
#include <inout.h>
#include <vga.h>
#include <video.h>
#include <mem.h>

#define DOS_DRIVE_A 0
#define DOS_DRIVE_D 3

// DOSBox entry points
extern int _main(int argc, char *argv[]);
extern void swapInDrive(int drive, unsigned int position);
static void runMain() { _main(0, nullptr); }

// ---- the coroutines: how the driver jumps in and out of dosbox ------------
cothread_t _emuCoroutine;
cothread_t _driverCoroutine;

// ---- the virtual clock ----------------------------------------------------
static double ticksTarget;
uint32_t _ticksElapsed;
uint32_t _GetTicks() { return _ticksElapsed; }
void _Delay(uint32_t ticks)
{
	_ticksElapsed += ticks;
	co_switch(_driverCoroutine);
}

// The DOS video mode's own refresh rate (written by vga_draw)
int _refreshRateNumerator = 0;
int _refreshRateDenominator = 0;

// ---- the in-guest file directory (floppies and CDs live here) -------------
jaffarCommon::file::MemoryFileDirectory _memFileDirectory;

// ---- the writable hard disk, which does NOT (see sparse-disk.h) -----------
SparseDisk _sparseHardDisk;
std::string _sparseHardDiskName;

// ---- audio: the mixer tees its converted output here ----------------------
std::vector<int16_t> _audioSamples;

// ---- keyboard: per-frame press/release sets (keyboard.cpp applies them) ---
static std::set<KBD_KEYS> _prevPressedKeys;
extern std::set<KBD_KEYS> _pressedKeys;
extern std::set<KBD_KEYS> _releasedKeys;

// ---- mouse ----------------------------------------------------------------
extern int mickey_threshold;
extern bool user_cursor_locked;
// The keyboard controller's AUX (PS/2 mouse) port (keyboard.cpp)
int KEYBOARD_AUX_Active();
void KEYBOARD_AUX_Event(float x, float y, Bitu buttons, int scrollwheel);
unsigned char KEYBOARD_AUX_Resolution();
// Set when a guest driver asks VMware's backdoor for absolute mode (mouse.cpp):
// VBADOS' VBMOUSE.EXE under DOS and Windows 3.x, and guest-tools/chimabs under
// Windows 9x. Such a guest reads where the pointer IS from the port.
extern volatile bool vmware_mouse;

// ---- the Chimera pointer port (chimera#135) --------------------------------
// VMware's backdoor answers in EBX, ECX and EDX, which a ring-3 program under
// Windows 9x never sees: the VMM traps its IN and performs the read itself, in
// ring 0, with its own registers, and hands back only the value read. So the
// absolute position is also offered where that value is all there is: a dword
// read of CHIMERA_POINTER_PORT is X << 16 | Y on the 0..65535 plane - Mouse
// Position's own units, mouse_event(MOUSEEVENTF_ABSOLUTE)'s too - and a word
// read of CHIMERA_POINTER_ID_PORT is "CP", so a reader can tell it is here.
// guest-tools/chimabs is the reader.
//
// A guest that has read the position within the last CLIENT_FRAMES frames
// places its own pointer, so Mouse Position stops ALSO reaching it as relative
// motion. Only the position: Mouse Speed stays relative - it is what a
// DirectInput game reads - and does not move the port's position, so the
// two never stack. When the reader stops (Windows exits to DOS) relative
// motion comes back by itself.
#define CHIMERA_POINTER_PORT 0x5664u
#define CHIMERA_POINTER_ID_PORT 0x5666u
#define CHIMERA_POINTER_ID 0x5043u
#define CLIENT_FRAMES 30u
static uint32_t g_pointerWire = 0x80008000u;
static uint32_t g_frameCount = 0, g_lastPointerRead = 0;
static bool g_pointerRead = false;

static Bitu ChimeraPointerRead(Bitu port, Bitu iolen)
{
	if (port == CHIMERA_POINTER_ID_PORT) return CHIMERA_POINTER_ID;
	g_pointerRead = true;
	g_lastPointerRead = g_frameCount;
	return iolen >= 4 ? g_pointerWire : (g_pointerWire >> 16);
}
// Mouse Position X/Y is a point on the guest's screen as a FRACTION of it:
// 0..65535 across whatever the machine is drawing, neutral 32768 in the middle,
// which is the one convention every Chimera core uses (chimera
// docs/porting-a-core.md, "A point on the screen").
//
// 65536, not 65535, is the divisor: 65535 is the largest VALUE and 65536 the
// number of STEPS, so dividing by 65536 maps the wire onto 0..W-1 on its own.
// Dividing by 65535 lands the maximum one pixel past the last one and needs
// the clamp below to save it - which the clamp does, so this is a matter of
// not depending on it rather than a difference anything can observe. Measured:
// swapping the two changes no reading this core's gate can take.
#define MOUSE_ABS_STEPS 65536
#define MOUSE_ABS_MAX 65535

// ---- drive activity, one flag per KIND OF MEDIA ---------------------------
// Set wherever a sector is actually read or written - the CD emulation in
// cdrom_image.cpp and drive_iso.cpp, the disk emulation in bios_disk.cpp,
// drive_fat.cpp and bios_vhd.cpp - and cleared at the top of every frame, so
// what the frontend reads is "was this drive touched during the frame just
// run" and nothing longer-lived than that.
bool _cdDriveUsed = false;
bool _diskDriveUsed = false;
bool _floppyDriveUsed = false; // drive_fat.cpp tells a floppy from the hard disk

// ---- configuration composition ---------------------------------------------

static std::string _composedConf;

// setup.cpp's ParseConfigFile reads this when it cannot open the file
extern "C" const char *chimera_composed_conf()
{
	return _composedConf.empty() ? nullptr : _composedConf.c_str();
}

// The free fonts DOSBox-X looks for by name (FREECG98.BMP for PC-98 text, Unifont
// as FONTX2 for DOS/V and JEGA), served from the binary: the sandbox has no
// writable file system to put them in. DOSBox-X asks here only after the work
// directory (patches: int10.cpp, int_dosv.cpp), so a real NEC FONT.ROM - the
// pc98FontRom firmware - or a font the user's conf names still wins.
extern "C" FILE *chimera_bundled_file(const char *name)
{
	const char *base = strrchr(name, '/');
	base = base ? base + 1 : name;
	for (const auto &font : dosdrv_fonts)
		if (strcmp(base, font.name) == 0)
			return fmemopen(const_cast<unsigned char *>(font.data), font.len, "rb");
	return nullptr;
}

// ---- .dcp floppy images ----------------------------------------------------
//
// DCP is a PC-98 dump format (the "DiskCopy" of Japanese doujin/net dumps):
// a 162-byte header - one byte of media type, 160 bytes of per-track "this
// track is in the file" flags, one "every track is in the file" flag - and
// then the tracks that are present, in order, as plain sector runs. A track
// not in the file reads as 0xE5. Nothing in DOSBox-X reads it, and its sector
// layer wants a flat image, so a .dcp is DECODED when it is opened: the flat
// image is built once in memory (one buffer per name, so a mount and a boot
// share what they write) and every open of that name is an fmemopen over it.
// The result is exactly the raw image the same disk would be as .hdm, which
// DOSBox-X types by size (1232K for the 1.25 MB format that every PC-98 game
// disk is), and writes land in the buffer for the session. The layouts are
// the ones Neko Project II accepts (fdd_head_dcp.h); the N88-BASIC ones
// (0x11, 0x19, 0x21) are not DOS disks and are refused.
namespace {
struct DcpFormat { uint8_t media; uint16_t tracks; uint16_t sectors; uint16_t sectorSize; };
const DcpFormat dcpFormats[] = {
	{ 0x01, 154,  8, 1024 }, // 2HD  8 sectors, 1.25 MB - the PC-98 standard
	{ 0x02, 160, 15,  512 }, // 2HD 15 sectors, 1.21 MB
	{ 0x03, 160, 18,  512 }, // 2HQ 18 sectors, 1.44 MB
	{ 0x04, 160,  8,  512 }, // 2DD  8 sectors, 640 KB
	{ 0x05, 160,  9,  512 }, // 2DD  9 sectors, 720 KB
	{ 0x08, 154,  9, 1024 }, // 2HD  9 sectors
};
const size_t DCP_HEADER = 162;
std::map<std::string, std::vector<uint8_t>> _dcpImages;

bool endsWithNoCase(const char *name, const char *ext)
{
	const size_t n = strlen(name), e = strlen(ext);
	return n >= e && strcasecmp(name + n - e, ext) == 0;
}
} // namespace

// fopen_lock (dos_programs.cpp) asks here first; NULL means "not a .dcp, open
// it yourself". `readonly` is cleared: the decoded image takes writes.
extern "C" FILE *chimera_dcp_open(const char *name, bool *readonly)
{
	if (name == NULL || !endsWithNoCase(name, ".dcp")) return NULL;
	auto it = _dcpImages.find(name);
	if (it == _dcpImages.end()) {
		FILE *f = fopen(name, "rb");
		if (f == NULL) return NULL;
		uint8_t head[DCP_HEADER];
		if (fread(head, 1, sizeof head, f) != sizeof head) { fclose(f); return NULL; }
		const DcpFormat *fmt = NULL;
		for (const DcpFormat &d : dcpFormats) if (d.media == head[0]) fmt = &d;
		if (fmt == NULL) {
			fprintf(stderr, "dcp: %s: media type 0x%02x is not a DOS disk this core reads\n", name, head[0]);
			fclose(f);
			return NULL;
		}
		const size_t trackSize = (size_t)fmt->sectors * fmt->sectorSize;
		std::vector<uint8_t> image((size_t)fmt->tracks * trackSize, 0xE5);
		const bool all = head[161] == 0x01;
		size_t present = 0;
		for (unsigned t = 0; t < fmt->tracks; t++) {
			if (!all && head[1 + t] != 0x01) continue;
			if (fread(image.data() + t * trackSize, 1, trackSize, f) != trackSize) {
				fprintf(stderr, "dcp: %s: track %u is missing from the file\n", name, t);
				fclose(f);
				return NULL;
			}
			present++;
		}
		fclose(f);
		fprintf(stderr, "dcp: %s: media 0x%02x, %zu of %u tracks in the file, %zu-byte image\n",
			name, head[0], present, fmt->tracks, image.size());
		it = _dcpImages.emplace(name, std::move(image)).first;
	}
	if (readonly) *readonly = false;
	return fmemopen(it->second.data(), it->second.size(), "r+b");
}

static bool wantsDosvFonts(const DosDrvMachine &m) { return m.videoCardType == "jega" || m.extraConf.find("dosv") != std::string::npos; }

// Use Chimera Mouse Driver, where it means something: the drivers and the
// disk they come on are IBM PC ones, so a PC-98 machine gets neither.
bool dosdrv_mouse_disk_wanted(const DosDrvMachine &m)
{
	return m.chimeraMouseDriver && m.videoCardType.compare(0, 4, "pc98") != 0;
}

std::string dosdrv_compose_conf(const DosDrvMachine &m)
{
	std::string conf((const char *)dosdrv_conf_base, dosdrv_conf_base_len);
	conf += "\n";
	// base.conf and then the SETTINGS - nothing between them. There used to be
	// a machine-preset .conf blob here, appended after base.conf and before
	// these sections, which meant it overrode the user for every key the
	// settings did not re-state. The presets are declared to the frontend now
	// (waterbox.config "presets"), which resolves them into these very
	// settings before the core is asked for anything.
	//
	// The section order below still mirrors the author's BizHawk integration
	// (DOSBox.cs's configuration composition), so the same settings produce
	// the same machine and a finished BizHawk movie stays convertible; the
	// sections the ex-preset keys need ([video], [dos], the disk controllers)
	// had no counterpart there and go after them.
	conf += "[joystick]\njoysticktype = ";
	conf += (m.joystick1 || m.joystick2) ? "2axis\n" : "none\n";
	conf += "[speaker]\n";
	// base.conf's own spelling of this bool. The BizHawk composition wrote
	// "Enabled"/"Disabled" here, which DOSBox-X's bool parser accepts as the
	// same thing (Value::set_bool lowcases and takes enabled/disabled), but
	// saying it the way the conf it overrides says it lets the composed text be
	// compared against base.conf line for line.
	conf += m.pcSpeaker == "disabled" ? "pcspeaker = false\n" : "pcspeaker = true\n";
	conf += "\n[sblaster]\n";
	conf += "sbtype = " + m.soundBlasterModel + "\n";
	if (m.soundBlasterIRQ != -1) conf += "irq = " + std::to_string(m.soundBlasterIRQ) + "\n";
	conf += "\n[dosbox]\n";
	conf += "memsize = " + std::to_string(m.memsizeMB) + "\n";
	conf += "memsizekb = " + std::to_string(m.memsizeKB) + "\n";

	conf += "\n[autoexec]\n@echo off\n";
	// what the loaded file IS: the frontend mounts it under the fixed name
	// "rom" and the extension (rom.name) says how the machine takes it
	// extra images (the rom2..romN convention) join the mount as a swap
	// list; the disk-swap input controls cycle through them
	bool mountedA = false, mountedD = false;
	if (!m.floppyImages.empty() || !m.cdImages.empty()) {
		// project mode: the slot map named every image; each list mounts on
		// its own drive (mixed media works), listed order = swap order
		auto mountList = [&conf](char drive, const std::vector<std::string> &names, const char *type) {
			if (names.empty()) return;
			conf += std::string("imgmount ") + drive;
			for (const std::string &n : names) {
				bool quote = n.find(' ') != std::string::npos;
				conf += quote ? " \"" + n + "\"" : " " + n;
			}
			conf += std::string(" -t ") + type + "\n";
		};
		mountList('a', m.floppyImages, "floppy");
		mountList('d', m.cdImages, "iso");
		mountedA = !m.floppyImages.empty();
		mountedD = !m.cdImages.empty();
	} else {
		std::string extras;
		for (int32_t i = 0; i < m.extraImageCount; i++) {
			extras += " rom" + std::to_string(i + 2);
		}
		static const char *floppyExts[] = { ".ima", ".img", ".xdf", ".fdi", ".hdm", ".nfd", ".d88", ".dcp" };
		for (const char *e : floppyExts) {
			if (m.romExt == e) { conf += "imgmount a rom" + extras + " -t floppy\n"; mountedA = true; break; }
		}
		if (m.romExt == ".iso" || m.romExt == ".cue") {
			conf += "imgmount d rom" + extras + " -t iso\n";
			mountedD = true;
		}
	}
	if (m.hddMounted) conf += m.hddIsHdi ? "imgmount c HardDiskDrive.hdi\n" : "imgmount c HardDiskDrive.img\n";

	// ---- Use Chimera Mouse Driver (chimera#135) -------------------------------
	// The drivers' disk goes in B:, the drive nothing else in a project uses,
	// so A:'s swap chain and the disk-swap inputs are untouched. Its installer
	// then runs against C: BEFORE the shell moves and before a boot - the one
	// moment Windows is certainly not running, so its files may change. It
	// finds Windows itself, writes only what is missing, and says something
	// only when it wrote. /BOOT: C: then boots its own DOS, which has none of
	// this core's INT 33h, so Windows 3.x needs VBMOUSE.EXE loaded first.
	if (dosdrv_mouse_disk_wanted(m)) {
		conf += "imgmount b " DOSDRV_MOUSE_DISK " -t floppy\n";
		if (m.hddMounted && !m.hddIsHdi)
			conf += m.bootDrive == "c" ? "B:\\INSTALL.EXE /AUTO /BOOT\n" : "B:\\INSTALL.EXE /AUTO\n";
	}

	// ---- where the shell starts ----------------------------------------------
	// DOSBox-X leaves its shell on Z:, its own virtual drive of built-in
	// commands, which is never where anything the project supplied lives. The
	// Initial Drive setting moves it to a real one. 'auto' takes the first that
	// exists of A:, D:, C: - a floppy is the most specific thing a project can
	// give (it is usually THE program), a CD next, and the hard disk last since
	// it may only be the formatted scratch disk.
	//
	// A drive that was asked for by name but is not mounted falls back to the
	// same order and SAYS SO, rather than leaving the shell on a letter that
	// answers "Drive does not exist" to everything typed at it. And with no
	// drive at all - possible, because a project may consist of nothing but a
	// .conf - the shell stays on Z:, which is the only honest place left.
	{
		auto mounted = [&](const std::string &d) {
			return (d == "a" && mountedA) || (d == "d" && mountedD) || (d == "c" && m.hddMounted);
		};
		std::string drive = m.initialDrive;
		if (drive != "auto" && !mounted(drive)) {
			printf("Initial Drive %s: is not mounted; using the first mounted of A:, D:, C:\n",
				drive.c_str());
			drive = "auto";
		}
		if (drive == "auto") drive = mountedA ? "a" : mountedD ? "d" : m.hddMounted ? "c" : "";
		if (!drive.empty()) conf += drive + ":\n";
	}
	// ---- Start Command: the program the prompt runs, as if typed there ------
	// (one line, after the drive move; a boot never comes back to the shell)
	if (!m.startCommand.empty() && m.bootDrive != "a" && m.bootDrive != "c") {
		std::string cmd;
		for (char c : m.startCommand)
			if (c != '\r' && c != '\n') cmd += c;
		if (!cmd.empty()) conf += cmd + "\n";
	}
	if (m.bootDrive == "a" || m.bootDrive == "c") {
		// the very last autoexec line: boot never returns to the shell
		// (a chimera addition; BizHawk movies run with bootDrive none)
		conf += "boot " + m.bootDrive + ":\n";
	}

	// BizHawk emits [cpu] and the machine override AFTER the autoexec
	conf += "\n[cpu]\n";
	// ALWAYS a fixed count. DOSBox-X's own "auto" and "max" chase the host's
	// speed, which is a different machine on every PC and not a machine a movie
	// can be replayed on.
	conf += "cycles = fixed " + std::to_string(m.cpuCycles) + "\n";
	conf += "cputype = " + m.cpuType + "\n";
	conf += "core = " + m.cpuCore + "\n";
	conf += "\n[dosbox]\n";
	conf += "machine = " + m.videoCardType + "\n";
	if (!m.badSector.empty()) {
		std::string clean;
		for (char c : m.badSector)
			if (c != '\r' && c != '\n') clean += c;
		if (!clean.empty()) conf += "badsector = " + clean + "\n";
	}

	// ---- the rest of the machine the ten presets describe -------------------
	conf += "\n[video]\n";
	conf += "vmemsize = " + std::to_string(m.videoMemoryMB) + "\n";
	conf += "vesa modelist width limit = " + std::to_string(m.vesaWidthLimit) + "\n";
	conf += "vesa modelist height limit = " + std::to_string(m.vesaHeightLimit) + "\n";
	conf += "\n[dos]\n";
	// "auto" is what an unset ver means, so it is left unset rather than
	// spelled out - base.conf's own empty value already says it.
	if (m.dosVersion != "auto") conf += "ver = " + m.dosVersion + "\n";
	conf += "hard drive data rate limit = " + std::to_string(m.hardDriveDataRate) + "\n";
	conf += "floppy drive data rate limit = " + std::to_string(m.floppyDriveDataRate) + "\n";
	{
		// One setting, five keys: Windows 3.11's and Windows 95's 32-bit disk
		// access needs the BIOS calls to move the controllers' registers and
		// raise v86-mode traps, on the IDE channels and on the floppy
		// controller alike. Nothing else in DOSBox-X reads them.
		const char *f = m.int13FakeIo ? "true" : "false";
		conf += "\n[fdc, primary]\nint13fakev86io = " + std::string(f) + "\n";
		conf += "\n[ide, primary]\nint13fakeio = " + std::string(f) + "\n";
		conf += "int13fakev86io = " + std::string(f) + "\n";
		conf += "\n[ide, secondary]\nint13fakeio = " + std::string(f) + "\n";
		conf += "int13fakev86io = " + std::string(f) + "\n";
		// the CD-ROM lives on the secondary channel, as it did on the hardware
		conf += "cd-rom insertion delay = " + std::to_string(m.cdromInsertionDelayMs) + "\n";
	}

	// ---- devices that need their ROM (chimera additions; silent when unset,
	// so a BizHawk movie's composition is byte for byte what it was) ---------
	// Every path is the work directory: that is where a firmware is mounted,
	// under the very name DOSBox-X looks for.
	if (m.midiDevice != "none") {
		// munt renders on the emulation thread (mt32.thread = false in the
		// base conf): a second thread would make the mix a race.
		conf += "\n[midi]\nmpu401 = intelligent\nmididevice = mt32\nmt32.romdir = ./\n";
		conf += std::string("mt32.model = ") + (m.midiDevice == "cm32l" ? "cm32l" : "mt32") + "\n";
		conf += "mt32.thread = false\n";
	}
	if (m.pc98FontRom || m.pc98SoundBios) {
		conf += "\n[pc98]\n";
		if (m.pc98FontRom) conf += "pc-98 try font rom = true\n";
		if (m.pc98SoundBios) conf += "pc-98 sound bios = true\npc-98 load sound bios rom file = true\n";
	}
	// before the user's conf, which may name fonts of its own
	if (wantsDosvFonts(m))
		conf += "\n[dosv]\nfontxsbcs16 = UnifontExMonoAnk.fontx2\nfontxdbcs = UnifontExMonoKanji.fontx2\n";
	if (m.ibmRomBasic) conf += "\n[dosbox]\nibm rom basic = IBMBASIC.ROM\n";
	if (m.vgaBiosRom) conf += "\n[video]\nvga bios use rom image = true\nvga bios rom image = VGABIOS.BIN\n";

	if (!m.extraConf.empty()) {
		conf += "\n";
		conf += m.extraConf;
		conf += "\n";
	}
	return conf;
}

// ONE table of what a declared setting name means, so the guest's settings
// channel and run-native's --setting cannot disagree about a machine. A value
// arrives as text because that is what both sides have; the declaration
// (waterbox.config) is what typed and bounded it before it got here.
bool dosdrv_machine_setting(DosDrvMachine &m, const std::string &name, const std::string &value)
{
	auto asInt = [&](int32_t &dst) { dst = (int32_t)strtol(value.c_str(), nullptr, 10); return true; };
	auto asBool = [&](bool &dst) {
		dst = value == "true" || value == "True" || value == "1";
		return true;
	};
	if (name == "videoCardType") { m.videoCardType = value; return true; }
	if (name == "memsizeMB") return asInt(m.memsizeMB);
	if (name == "memsizeKB") return asInt(m.memsizeKB);
	if (name == "cpuType") { m.cpuType = value; return true; }
	if (name == "cpuCycles") return asInt(m.cpuCycles);
	if (name == "cpuCore") { m.cpuCore = value; return true; }
	if (name == "soundBlasterModel") { m.soundBlasterModel = value; return true; }
	if (name == "soundBlasterIRQ") return asInt(m.soundBlasterIRQ);
	if (name == "videoMemoryMB") return asInt(m.videoMemoryMB);
	if (name == "vesaModelistWidthLimit") return asInt(m.vesaWidthLimit);
	if (name == "vesaModelistHeightLimit") return asInt(m.vesaHeightLimit);
	if (name == "dosVersion") { m.dosVersion = value; return true; }
	if (name == "hardDriveDataRateLimit") return asInt(m.hardDriveDataRate);
	if (name == "floppyDriveDataRateLimit") return asInt(m.floppyDriveDataRate);
	if (name == "int13FakeIo") return asBool(m.int13FakeIo);
	if (name == "badSector") { m.badSector = value; return true; }
	if (name == "cdromInsertionDelayMs") return asInt(m.cdromInsertionDelayMs);
	if (name == "pcSpeaker") { m.pcSpeaker = value; return true; }
	if (name == "bootDrive") { m.bootDrive = value; return true; }
	if (name == "initialDrive") { m.initialDrive = value; return true; }
	if (name == "startCommand") { m.startCommand = value; return true; }
	if (name == "midiDevice") { m.midiDevice = value; return true; }
	if (name == "pc98FontRom") return asBool(m.pc98FontRom);
	if (name == "pc98SoundBios") return asBool(m.pc98SoundBios);
	if (name == "ibmRomBasic") return asBool(m.ibmRomBasic);
	if (name == "vgaBiosRom") return asBool(m.vgaBiosRom);
	if (name == "chimeraMouseDriver") return asBool(m.chimeraMouseDriver);
	if (name == "joystick1Enabled") return asBool(m.joystick1);
	if (name == "joystick2Enabled") return asBool(m.joystick2);
	return false;
}

void dosdrv_media_counts(const DosDrvMachine &m, int32_t *floppies, int32_t *cds)
{
	int32_t f = 0, c = 0;
	if (!m.floppyImages.empty() || !m.cdImages.empty()) {
		f = (int32_t)m.floppyImages.size();
		c = (int32_t)m.cdImages.size();
	} else {
		/* the extras convention: the rom and rom2..romN all mount on ONE
		 * drive, chosen by the rom's extension - the same test as above */
		static const char *floppyExts[] = { ".ima", ".img", ".xdf", ".fdi", ".hdm", ".nfd", ".d88", ".dcp" };
		for (const char *e : floppyExts) {
			if (m.romExt == e) { f = 1 + m.extraImageCount; break; }
		}
		if (m.romExt == ".iso" || m.romExt == ".cue") c = 1 + m.extraImageCount;
	}
	if (floppies != nullptr) *floppies = f;
	if (cds != nullptr) *cds = c;
}

uint64_t dosdrv_formatted_disk(const std::string &name, const uint8_t **zst, size_t *zstLen)
{
	for (size_t i = 0; i < sizeof dosdrv_formatted_disks / sizeof dosdrv_formatted_disks[0]; i++) {
		if (name == dosdrv_formatted_disks[i].name) {
			if (zst) *zst = dosdrv_formatted_disks[i].zst;
			if (zstLen) *zstLen = dosdrv_formatted_disks[i].zstLen;
			return dosdrv_formatted_disks[i].imageSize;
		}
	}
	return 0;
}

// ---- the HDD memory file --------------------------------------------------
#define FAT_SECTOR_SIZE 512
static constexpr char writableHDDDstFile[] = "HardDiskDrive.img";
// A PC-98 .hdi is mounted under a name that says so: DOSBox-X types a disk by
// its extension - the header with the geometry is read, geometry detection is
// skipped, the FAT layer knows it is a hard disk - and the exported save data
// carries the same name, so it goes back into the hdd slot as what it is.
static constexpr char writableHDDDstFileHdi[] = "HardDiskDrive.hdi";

// The hard disk, seeded from a file the project mounted. Nothing is copied:
// the image stays on the host and is read a chunk at a time as the machine
// asks for it, and only WRITTEN chunks are held in guest memory. That is what
// lets a disk be larger than the sandbox and what keeps a savestate to the size
// of what changed rather than the size of the disk.
static bool openHardDiskFromFile(const std::string &srcFile, uint64_t size, bool hdi)
{
	if (size % FAT_SECTOR_SIZE > 0) {
		fprintf(stderr, "Hard disk image has a non-sector (%d) divisible size: %llu\n",
			FAT_SECTOR_SIZE, (unsigned long long)size);
		return false;
	}
	if (hdi) {
		// the header the disk layer will read (bios_disk.cpp, imageDisk_Sparse):
		// refused here, with the reason, rather than mounted as a disk of no
		// geometry that boots into nothing
		uint8_t head[32] = { 0 };
		FILE *f = fopen(srcFile.c_str(), "rb");
		if (f == NULL || fread(head, 1, sizeof head, f) != sizeof head) {
			if (f) fclose(f);
			fprintf(stderr, "Could not read the .hdi header of %s\n", srcFile.c_str());
			return false;
		}
		fclose(f);
		auto le32 = [&](int at) { return (uint32_t)head[at] | ((uint32_t)head[at + 1] << 8) | ((uint32_t)head[at + 2] << 16) | ((uint32_t)head[at + 3] << 24); };
		const uint32_t ofs = le32(8), hddsize = le32(12), sectorsize = le32(16);
		if (sectorsize == 0 || (sectorsize & (sectorsize - 1)) != 0 || sectorsize < 256 || sectorsize > 1024
			|| ofs == 0 || ofs % sectorsize != 0 || ofs % 1024 != 0 || hddsize < sectorsize || (uint64_t)hddsize + ofs > size + 4096) {
			fprintf(stderr, "%s is not a PC-98 .hdi this core reads (header %u, sector %u, size %u)\n",
				srcFile.c_str(), ofs, sectorsize, hddsize);
			return false;
		}
		printf("PC-98 .hdi: %u-byte header, %u bytes/sector, C/H/S %u/%u/%u\n",
			ofs, sectorsize, le32(28), le32(24), le32(20));
	}
	if (!_sparseHardDisk.openFile(srcFile, size)) {
		fprintf(stderr, "Could not open hard disk image: %s\n", srcFile.c_str());
		return false;
	}
	_sparseHardDiskName = hdi ? writableHDDDstFileHdi : writableHDDDstFile;
	return true;
}

// the name the disk is mounted under, which is the name its export carries
const char *dosdrv_hdd_name() { return _sparseHardDiskName.empty() ? writableHDDDstFile : _sparseHardDiskName.c_str(); }

// ...and one of the package's own formatted disks, which is a small
// decompressed head and then zeros all the way down. The zeros are not stored.
static bool openHardDiskFromZst(const uint8_t *zst, size_t zstLen, uint64_t dstSize)
{
	if (dstSize % FAT_SECTOR_SIZE != 0) {
		fprintf(stderr, "formatted disk size not sector divisible: %llu\n", (unsigned long long)dstSize);
		return false;
	}
	unsigned long long headLen = ZSTD_getFrameContentSize(zst, zstLen);
	if (headLen == ZSTD_CONTENTSIZE_ERROR || headLen == ZSTD_CONTENTSIZE_UNKNOWN || headLen > dstSize) {
		fprintf(stderr, "formatted disk head is not readable zstd\n");
		return false;
	}
	std::vector<uint8_t> head((size_t)headLen);
	size_t got = ZSTD_decompress(head.data(), head.size(), zst, zstLen);
	if (ZSTD_isError(got) || got != headLen) {
		fprintf(stderr, "formatted disk head failed to decompress\n");
		return false;
	}
	_sparseHardDisk.openHead(std::move(head), dstSize);
	_sparseHardDiskName = writableHDDDstFile;
	return true;
}

uint64_t dosdrv_hdd_size() { return _sparseHardDisk.size(); }

// The disk as it stands: base where nothing was written, overlay where it was.
// This is what an export is made of, and it is the same answer the machine gets
// when it reads a sector.
bool dosdrv_hdd_read(uint64_t offset, void *dst, size_t len)
{
	return _sparseHardDisk.isOpen() && _sparseHardDisk.read(offset, dst, len);
}

// ---- video: copied on demand when the render path says so -----------------
// The copy, its size and the switch below are in no savestate. Chimera's
// Turbo seek runs frames without drawing them and stores states on the way,
// and a state stored there must be the same bytes as one stored after the
// same frames drawn. Every frame drawn copies the whole picture again and
// the machine never reads it, so it is only output. It is a fixed buffer,
// not one allocated on the first frame drawn: an allocation made only on
// frames drawn moved everything the heap gave out after it.
static constexpr size_t VIDEO_MAX_PIXELS = 2560 * 2048; // waterbox.cpp's VID_MAX
ECL_INVISIBLE static uint32_t _videoPixels[VIDEO_MAX_PIXELS];
ECL_INVISIBLE static uint32_t *_videoBuffer = nullptr;
ECL_INVISIBLE static size_t _videoBufferSize = 0;
ECL_INVISIBLE static int _videoWidth = 0;
ECL_INVISIBLE static int _videoHeight = 0;

// Turbo. DOSBox-X has its own render kill switch - render.disablerender, the
// one behind its headless mode - and it is NOT usable here: switching it on
// mid-run leaves the machine somewhere else (measured, on the boot leg:
// conventional memory and physical RAM both diverge). The RENDER layer is
// wired into the VGA's event scheduling, so refusing a frame is a decision the
// emulated hardware notices. What is left, and is certainly safe, is the copy
// out: the finished surface never reaches this core's frame buffer.
ECL_INVISIBLE static bool _render = true;

void dosdrv_set_rendering(bool on)
{
	// Coming back, ask the RENDER layer to treat every line as changed. It
	// skips a row whose bytes match the last one it drew, and while turbo was
	// on it drew none - so without this the frontend would keep showing the
	// picture from before the gap until something on screen happened to move.
	// It is renderer bookkeeping, not machine state: the gate's turbo leg
	// compares every memory domain and finds them identical.
	if (on && !_render) render.scale.clearCache = true;
	_render = on;
}

void doRenderUpdateCallback()
{
	if (!_render) return;
	if (sdl.surface == nullptr || sdl.surface->pixels == nullptr) return;

	const int w = sdl.surface->w, h = sdl.surface->h;
	if (w <= 0 || h <= 0) return;

	// A ROW IS AS LONG AS THE SURFACE SAYS IT IS. This used to copy w*h*4 bytes
	// straight out of surface->pixels, which assumes the pitch is exactly w*4
	// and the surface is 32 bits deep. When the pitch is LARGER that reads the
	// wrong bytes into every row after the first; when it is SMALLER - which is
	// what a surface of any other depth would give - it reads past the end of
	// the surface entirely, and a read that leaves the guest's own memory is
	// the one kind of fault a sandbox cannot contain.
	const size_t rowBytes = (size_t)w * sizeof(uint32_t);
	const size_t pitch = (size_t)sdl.surface->pitch;
	if (pitch < rowBytes) return;   // not 32 bits deep: nothing safe to copy

	// a mode too big for the buffer is a black frame, not a write past it
	if ((size_t)w * (size_t)h > VIDEO_MAX_PIXELS) { _videoBuffer = nullptr; _videoWidth = _videoHeight = 0; _videoBufferSize = 0; return; }
	_videoBuffer = _videoPixels;
	_videoWidth = w;
	_videoHeight = h;
	_videoBufferSize = rowBytes * (size_t)h;

	const uint8_t *src = (const uint8_t *)sdl.surface->pixels;
	uint8_t *dst = (uint8_t *)_videoBuffer;
	for (int y = 0; y < h; y++) memcpy(dst + (size_t)y * rowBytes, src + (size_t)y * pitch, rowBytes);
}

// ---- driver state ---------------------------------------------------------
static uint32_t _lastFrameTicks = 0;

bool dosdrv_boot(const DosDrvConfig &cfg, std::string *err)
{
	_composedConf = cfg.confText;

	if (cfg.writableHDDImageSize == 0) {
		printf("No writable hard disk drive selected.\n");
	} else {
		bool result;
		if (!cfg.hddSeedFile.empty()) {
			printf("Hard disk '%s' as '%s' (%llu bytes), read on demand\n",
				cfg.hddSeedFile.c_str(), cfg.hddIsHdi ? writableHDDDstFileHdi : writableHDDDstFile, (unsigned long long)cfg.writableHDDImageSize);
			result = openHardDiskFromFile(cfg.hddSeedFile, cfg.writableHDDImageSize, cfg.hddIsHdi);
		} else {
			printf("Formatted hard disk '%s' (%llu bytes), zeros not stored\n",
				writableHDDDstFile, (unsigned long long)cfg.writableHDDImageSize);
			result = openHardDiskFromZst(cfg.hddSeedZst, cfg.hddSeedZstLen, cfg.writableHDDImageSize);
		}
		if (!result || !_sparseHardDisk.isOpen()) {
			if (err) *err = "error.hdd_not_opened";
			return false;
		}
	}

	// The mouse driver disk B: mounts (Use Chimera Mouse Driver): a memory
	// file made here, before the seal, from the head the binary carries.
	if (cfg.chimeraMouseDisk) {
		jaffarCommon::file::MemoryFile *disk = _memFileDirectory.fopen(DOSDRV_MOUSE_DISK, "w");
		if (disk == nullptr || disk->resize(dosdrv_mouse_disk_size) != 0
			|| jaffarCommon::file::MemoryFile::fwrite(dosdrv_mouse_disk_head, 1, sizeof dosdrv_mouse_disk_head, disk) != (int64_t)sizeof dosdrv_mouse_disk_head) {
			if (disk) _memFileDirectory.fclose(disk);
			if (err) *err = "error.mouse_disk";
			return false;
		}
		_memFileDirectory.fclose(disk);
	}

	// Dummy SDL drivers: the machine renders and mixes into memory
	setenv("SDL_VIDEODRIVER", "dummy", 1);
	setenv("SDL_AUDIODRIVER", "dummy", 1);

	printf("Starting DOSBox-X coroutine...\n");
	_driverCoroutine = co_active();
	constexpr size_t stackSize = 4 * 1024 * 1024;
	_emuCoroutine = co_create(stackSize, runMain);
	co_switch(_emuCoroutine); // runs _main until dosbox's first yield

	stick[0].enabled = cfg.joystick1Enabled;
	stick[1].enabled = cfg.joystick2Enabled;
	for (int i = 0; i < 2; i++) {
		stick[i].xpos = 0.0;
		stick[i].ypos = 0.0;
		stick[i].button[0] = false;
		stick[i].button[1] = false;
	}

	user_cursor_locked = true;

	ticksTarget = 0.0;
	_ticksElapsed = 0;
	return true;
}

void dosdrv_frame(const DosDrvInput &f)
{
	_cdDriveUsed = false;
	_diskDriveUsed = false;
	_floppyDriveUsed = false;

	// Keyboard: diff against the previous frame into press/release sets
	_releasedKeys.clear();
	_pressedKeys.clear();
	std::set<KBD_KEYS> newPressedKeys;
	for (int i = 0; i < DOSDRV_KEY_COUNT; i++) {
		auto key = (KBD_KEYS)i;
		bool wasPressed = _prevPressedKeys.find(key) != _prevPressedKeys.end();
		if (f.keys[i] != 0) {
			if (!wasPressed) _pressedKeys.insert(key);
			newPressedKeys.insert(key);
		} else if (wasPressed) {
			_releasedKeys.insert(key);
		}
	}
	_prevPressedKeys = newPressedKeys;

	// Drive swapping
	if (f.insertFloppyDisk >= 0) {
		printf("Swapping to Floppy Disk: %d\n", f.insertFloppyDisk);
		swapInDrive(DOS_DRIVE_A, (unsigned)f.insertFloppyDisk + 1); // 0 is A:
	}
	if (f.insertCDROM >= 0) {
		printf("Swapping to CDROM: %d\n", f.insertCDROM);
		swapInDrive(DOS_DRIVE_D, (unsigned)f.insertCDROM + 1); // 3 is D:
	}

	// Joysticks
	for (int i = 0; i < 2; i++) {
		const DosDrvJoystick &j = i == 0 ? f.joy1 : f.joy2;
		if (!stick[i].enabled) continue;
		// the stick's analog position, as DOSBox-X takes a host stick's axis
		// (sdl_mapper.cpp: value / 32768.0); a held direction puts it at the end
		stick[i].xpos = (float)(j.x / 32768.0);
		stick[i].ypos = (float)(j.y / 32768.0);
		if (j.up) stick[i].ypos = -1.0f;
		if (j.down) stick[i].ypos = 1.0f;
		if (j.left) stick[i].xpos = -1.0f;
		if (j.right) stick[i].xpos = 1.0f;
		stick[i].button[0] = j.button1;
		stick[i].button[1] = j.button2;
	}

	// Mouse
	//
	// WHAT THE SCREEN IS. Nothing declared in waterbox.config can be the guest's
	// screen, because a DOS box changes video mode whenever it likes. What CAN
	// be is the range INT 33h keeps for the mode it is in: Mouse_AfterNewVideoMode
	// sets mouse.min_x/max_x per mode, and functions 07h and 08h let the guest
	// move them. So the fraction on the wire is resolved against THAT, here,
	// every frame - which is how an absolute position follows a mode change
	// without any number in this file knowing what the modes are.
	//
	// This used to be resolved against a constant 800x600 while the config
	// declared a 2560x2048 plane, so an axis at its maximum came out as 3.2x
	// the screen width: pointing at the middle of the window put the cursor
	// 1.6x past the right edge, and the right-hand two thirds of the window
	// could not be reached at all.
	// asked for every frame: cheap, and it survives anything that rebuilds the
	// I/O tables under a running machine
	IO_RegisterReadHandler(CHIMERA_POINTER_PORT, &ChimeraPointerRead, IO_MA);
	IO_RegisterReadHandler(CHIMERA_POINTER_ID_PORT, &ChimeraPointerRead, IO_MA);
	g_frameCount++;
	const bool pointerClient = g_pointerRead && g_frameCount - g_lastPointerRead <= CLIENT_FRAMES;

	const int32_t screenW = (int32_t)mouse.max_x - (int32_t)mouse.min_x + 1;
	const int32_t screenH = (int32_t)mouse.max_y - (int32_t)mouse.min_y + 1;
	const int32_t posPxX = screenW > 0 ? (int32_t)(((int64_t)f.mouse.posX * screenW) / MOUSE_ABS_STEPS) : 0;
	const int32_t posPxY = screenH > 0 ? (int32_t)(((int64_t)f.mouse.posY * screenH) / MOUSE_ABS_STEPS) : 0;

	// WHEN THE POSITION APPLIES: while Mouse Set Position is held, and only then
	// (user-decided, 2026-10-08; chimera#210, chimera#211).
	//
	// It used to be per axis and implicit: an axis whose Mouse Speed was zero
	// was driven by its position, every frame. Two things were wrong with that.
	// A position axis nobody touches rests at the middle of the screen, so the
	// frame after a movie stopped pointing somewhere the pointer was sent back
	// to the middle - an untouched cell was a command (#210). And a hand on a
	// real mouse moves both at once, so while it moved the speed was never
	// zero, the position was ignored, and the pointer was thrown about by the
	// relative path until the hand stopped (#211).
	//
	// Now the button says it. Held: the pointer is put at Mouse Position X/Y,
	// both axes, and the speeds are ignored. Not held: the position is ignored
	// - the pointer stays where it is - and a speed moves it, as a mouse does.
	//
	// WHERE THE POINTER IS is kept as the position is given: a fraction of the
	// screen, 0..65535. Placing it sets that; a speed, which is in guest
	// pixels, moves it by that many pixels of the screen as it is now. A guest
	// that is only told how far (the PS/2 packet, INT 33h's mickeys) gets the
	// difference between where the pointer was and where it is put - taken in
	// PIXELS, both resolved against the range INT 33h has NOW. A wire unit is
	// about a hundredth of a pixel at 640 wide, so differencing the wire would
	// send motion a hundred times too large; and the range moves with the
	// video mode, so remembering last frame's pixel differenced a pixel of the
	// old range against one of the new, and a mode change under a position
	// nobody moved was sent as motion (Windows 98 boots through 512x200 into
	// 640x400: chimera#176). A pointer that is not moved moves nothing,
	// whatever the mode does.
	//
	// It starts in the middle, which is where a machine puts its own pointer.
	// All of this is ordinary guest memory, so a savestate carries it.
	static int32_t atX = MOUSE_ABS_STEPS / 2, atY = MOUSE_ABS_STEPS / 2;
	const bool placed = f.mouse.setPosition;
	const int32_t atPxX = screenW > 0 ? (int32_t)(((int64_t)atX * screenW) / MOUSE_ABS_STEPS) : 0;
	const int32_t atPxY = screenH > 0 ? (int32_t)(((int64_t)atY * screenH) / MOUSE_ABS_STEPS) : 0;
	const int32_t mouseSpeedX = placed ? posPxX - atPxX : f.mouse.speedX;
	const int32_t mouseSpeedY = placed ? posPxY - atPxY : f.mouse.speedY;
	if (placed) {
		atX = f.mouse.posX;
		atY = f.mouse.posY;
	} else {
		atX += screenW > 0 ? (int32_t)(((int64_t)mouseSpeedX * MOUSE_ABS_STEPS) / screenW) : 0;
		atY += screenH > 0 ? (int32_t)(((int64_t)mouseSpeedY * MOUSE_ABS_STEPS) / screenH) : 0;
	}
	atX = std::min(std::max(atX, 0), (int32_t)MOUSE_ABS_MAX);
	atY = std::min(std::max(atY, 0), (int32_t)MOUSE_ABS_MAX);

	// A PLACED POINTER IS ASSERTED EVERY FRAME IT IS HELD, not only when it
	// changes. A fraction of the screen is not a fixed pixel: the same 32768 is
	// pixel 160 in a 320-wide mode and pixel 320 in a 640-wide one, so the
	// pixel has to be recomputed and rewritten whenever the machine redraws -
	// and Mouse_AfterNewVideoMode resets the cursor to the middle of the new
	// range on every mode set, which a position that only wrote itself on a
	// change would never recover from.
	//
	// A pointer that is not being placed is moved by the speed and nothing
	// else: with no speed it is left exactly where it is.
	if (placed) {
		mouse.x = (double)(mouse.min_x + posPxX);
		mouse.y = (double)(mouse.min_y + posPxY);
	} else {
		mouse.x += (double)mouseSpeedX;
		mouse.y += (double)mouseSpeedY;
	}
	if (mouse.x < (double)mouse.min_x) mouse.x = (double)mouse.min_x;
	else if (mouse.x > (double)mouse.max_x) mouse.x = (double)mouse.max_x;
	if (mouse.y < (double)mouse.min_y) mouse.y = (double)mouse.min_y;
	else if (mouse.y > (double)mouse.max_y) mouse.y = (double)mouse.max_y;

	// A GUEST IN ABSOLUTE MODE IS TOLD WHERE, NOT HOW FAR (chimera#135). Once a
	// driver reads the position from a port, relative motion for the same move
	// would be applied twice: under Windows 9x, chimabs places the cursor while
	// Windows' own PS/2 driver would still accelerate the same move into it. So
	// the PS/2 event still fires - VBMOUSE.EXE reads the VMware port when it
	// does, and the buttons travel on it - but it carries no motion while the
	// pointer is being placed. VBMOUSE ignores packet motion altogether in
	// absolute mode and takes a speed through the VMware position (below);
	// chimabs only follows a placed pointer, so for it a speed stays relative
	// motion.
	if (mouseSpeedX != 0 || mouseSpeedY != 0) {
		const bool absX = vmware_mouse || (pointerClient && placed);
		const bool absY = absX;
		float adjustedDeltaX = (float)mouseSpeedX * (absX ? 0.0f : f.mouse.sensitivity);
		float adjustedDeltaY = (float)mouseSpeedY * (absY ? 0.0f : f.mouse.sensitivity);

		float dx = adjustedDeltaX * mouse.pixelPerMickey_x;
		float dy = adjustedDeltaY * mouse.pixelPerMickey_y;

		mouse.mickey_x = adjustedDeltaX * mouse.mickeysPerPixel_x;
		mouse.mickey_y = adjustedDeltaY * mouse.mickeysPerPixel_y;

		mouse.mickey_accum_x += (dx * mouse.mickeysPerPixel_x);
		mouse.mickey_accum_y += (dy * mouse.mickeysPerPixel_y);

		// A guest that switched the PS/2 mouse on through the BIOS (INT 15h
		// C2h: the DOS and Windows 3.x/9x PS/2 drivers) or by programming the
		// keyboard controller itself gets the motion as AUX packets on the
		// keyboard controller, as upstream's Mouse_CursorMoved hands it on.
		// Since DOSBox-X 2026.12.01 the BIOS callback reads those packets and
		// nothing else; before, it was handed mouse.ps2x/ps2y, which no longer
		// reach it (chimera#780).
		//
		// A Mouse Speed of N stays N counts in the packet, which is what the
		// callback was handed before. KEYBOARD_AUX_Event multiplies by the
		// resolution the guest set (2^r counts a millimetre) and divides by
		// 16, upstream's scale for a host mouse; this undoes it exactly, so the
		// same speed moves Windows' pointer as far as it did.
		if (KEYBOARD_AUX_Active()) {
			const float toCounts = 16.0f / (float)(1u << (KEYBOARD_AUX_Resolution() & 3u));
			KEYBOARD_AUX_Event(adjustedDeltaX * toCounts, adjustedDeltaY * toCounts, mouse.buttons, 0);
		} else {
			mouse.ps2x += adjustedDeltaX;
			mouse.ps2y += adjustedDeltaY;
			if (mouse.ps2x >= 32768.0) mouse.ps2x -= 65536.0;
			else if (mouse.ps2x <= -32769.0) mouse.ps2x += 65536.0;
			if (mouse.ps2y >= 32768.0) mouse.ps2y -= 65536.0;
			else if (mouse.ps2y <= -32769.0) mouse.ps2y += 65536.0;

			Mouse_AddEvent(MOUSE_HAS_MOVED);
		}
	}

	// The same movement, offered a second time as an ABSOLUTE position.
	//
	// DOSBox-X implements VMware's absolute-pointer backdoor (port 0x5658, in
	// src/ints/mouse.cpp, enabled by vmware=true in the base conf): a guest
	// driver that asks for absolute mode reads the cursor position off that
	// port instead of integrating the PS/2 deltas. That is what lets a guest
	// OS which keeps its OWN accelerated cursor - Windows 3.1 through 9x - be
	// pointed AT a place rather than nudged towards one, and it is why the
	// per-packet PS/2 limit of +/-255 stops mattering. Drivers for it already
	// exist; upstream's comment names vmwmouse for Windows 3.1.
	//
	// Only sdlmain.cpp and render.cpp ever fed it, and neither runs headless,
	// so until now the port answered with the centre of the screen forever.
	// These are the calls they make.
	//
	// THE WIRE IS ALREADY THE PROTOCOL'S RANGE. VMware's absolute pointer
	// answers 0..0FFFFh across the screen, and so does Mouse Position X/Y, so a
	// position needs no conversion here at all: declare the plane as the wire's
	// own range and the scaling in mouse.cpp becomes an identity. That also
	// keeps this path independent of the INT 33h cursor range, which is what
	// the other path resolves against - and which means nothing to the guests
	// this one exists for, since a Windows mouse driver never calls INT 33h.
	//
	// A Mouse Speed still moves a guest in absolute mode: where the pointer is
	// (above) has already taken it, converted up to wire units against the
	// live screen.
	//
	// The plane is restated every frame rather than once at boot because
	// render.cpp says it too, from the SDL window's geometry, every time the
	// video mode changes - and headless there is no window for those numbers to
	// mean anything. Said once at boot, the first mode change silently replaced
	// it and every position after that was scaled against the wrong width.
	if (mouseSpeedX != 0 || mouseSpeedY != 0) {
		VMWARE_ScreenParams(0, 0, MOUSE_ABS_MAX, MOUSE_ABS_MAX, false);
		VMWARE_MousePosition((uint16_t)atX, (uint16_t)atY);
	}

	// The Chimera port says where the pointer was last PLACED, every frame it
	// is held, and follows nothing else: let go, it keeps saying the same
	// place - so its reader leaves the pointer there (chimera#210) - and a
	// speed stays relative motion for that reader.
	//
	// Its reader acts only when what it reads CHANGES (chimabs keeps the last
	// value it saw), and it cannot know that Windows' own pointer was moved
	// since by a speed. So a pointer placed again on the very spot it was
	// placed before would not be put back there. The lowest bit of X - a
	// sixty-five-thousandth of the screen's width, far below a pixel - is
	// therefore not position but a mark: it turns over each time the pointer
	// is placed after a speed has moved it, and the value read is new.
	static bool movedSincePlaced = false;
	static uint32_t placeMark = 0;
	if (!placed && (mouseSpeedX != 0 || mouseSpeedY != 0)) movedSincePlaced = true;
	if (placed) {
		if (movedSincePlaced) placeMark ^= 1u;
		movedSincePlaced = false;
		g_pointerWire = ((((uint32_t)atX & ~1u) | placeMark) << 16) | (uint32_t)atY;
	}

	// Buttons go to both interfaces; the numbering is the same on each
	// (0 left, 1 right, 2 middle), and a guest in absolute mode reads its
	// button state from the port too.
	if (f.mouse.leftPressed) { Mouse_ButtonPressed(0); VMWARE_MouseButtonPressed(0); }
	if (f.mouse.middlePressed) { Mouse_ButtonPressed(2); VMWARE_MouseButtonPressed(2); }
	if (f.mouse.rightPressed) { Mouse_ButtonPressed(1); VMWARE_MouseButtonPressed(1); }
	if (f.mouse.leftReleased) { Mouse_ButtonReleased(0); VMWARE_MouseButtonReleased(0); }
	if (f.mouse.middleReleased) { Mouse_ButtonReleased(2); VMWARE_MouseButtonReleased(2); }
	if (f.mouse.rightReleased) { Mouse_ButtonReleased(1); VMWARE_MouseButtonReleased(1); }

	_audioSamples.clear();

	// Slice emulated time: run dosbox until this frame's tick target
	double fps = (double)f.framerateNumerator / (double)f.framerateDenominator;
	double ticksPerFrame = 1000.0 / fps;
	auto t0 = _ticksElapsed;
	ticksTarget += ticksPerFrame;
	while (_ticksElapsed < (uint32_t)ticksTarget) co_switch(_emuCoroutine);
	_lastFrameTicks = _ticksElapsed - t0;
}

const uint32_t *dosdrv_video(int *w, int *h)
{
	if (w) *w = _videoWidth;
	if (h) *h = _videoHeight;
	return _videoBuffer;
}

const int16_t *dosdrv_audio(int *sample_pairs)
{
	if (sample_pairs) *sample_pairs = (int)(_audioSamples.size() / 2);
	return _audioSamples.data();
}

uint32_t dosdrv_last_frame_ticks() { return _lastFrameTicks; }
uint32_t dosdrv_ticks_elapsed() { return _ticksElapsed; }

void dosdrv_refresh_rate(int *numerator, int *denominator)
{
	if (numerator) *numerator = _refreshRateNumerator;
	if (denominator) *denominator = _refreshRateDenominator;
}

bool dosdrv_cd_activity() { return _cdDriveUsed; }
bool dosdrv_disk_activity() { return _diskDriveUsed; }
bool dosdrv_floppy_activity() { return _floppyDriveUsed; }
bool dosdrv_input_was_read() { return true; } // no lag concept yet (as in BizHawk)

// ---- memory domains -------------------------------------------------------
#define DOS_CONVENTIONAL_MEMORY_SIZE (640 * 1024)
#define DOS_UPPER_MEMORY_SIZE (384 * 1024)
#define DOS_LOWER_MEMORY_SIZE (DOS_CONVENTIONAL_MEMORY_SIZE + DOS_UPPER_MEMORY_SIZE)

bool dosdrv_domain(int index, const char **name, uint8_t **data, uint64_t *size, bool *writable)
{
	const char *dn = nullptr;
	uint8_t *dd = nullptr;
	uint64_t ds = 0;
	bool dw = true;
	int i = 0;

	if (index == i++) { dn = "Conventional Memory"; dd = MemBase; ds = DOS_CONVENTIONAL_MEMORY_SIZE; }
	else if (index == i++) { dn = "Upper Memory Area"; dd = &MemBase[DOS_CONVENTIONAL_MEMORY_SIZE]; ds = DOS_UPPER_MEMORY_SIZE; }
	else if (index == i++) {
		int64_t highMemSize = (int64_t)MemSize - DOS_LOWER_MEMORY_SIZE;
		dn = "Extended Memory";
		if (highMemSize > 0) { dd = &MemBase[DOS_LOWER_MEMORY_SIZE]; ds = (uint64_t)highMemSize; }
		else { dd = MemBase; ds = 0; }
	}
	else if (index == i++) { dn = "Physical RAM"; dd = MemBase; ds = MemSize; }
	else if (index == i++) { dn = "Video RAM"; dd = vga.mem.linear; ds = vga.mem.memsize; }
	/* The hard disk is NOT a memory domain any more, and cannot be: it does
	 * not live in guest memory, so there is no address to hand over (see
	 * waterbox/sparse-disk.h). It was only ever a domain because it happened
	 * to be a buffer - a disk image is not the machine's memory, and what a
	 * person wants from it is the EXPORT, which is a whole mountable image. */
	else return false;

	if (name) *name = dn;
	if (data) *data = dd;
	if (size) *size = ds;
	if (writable) *writable = dw;
	return true;
}
