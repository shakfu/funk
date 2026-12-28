// Headless CLAP host: loads a midi-langs plugin and checks evaluation over UDP, clip and live
// playback at exact frames, stop, state, and the one-instance rule.
// Usage: test_clap_host <plugin binary> <cases file> <udp port>
//        test_clap_host <plugin binary> --sim <log>: simulator mode (CheckSim)
//        test_clap_host <plugin binary> --sim-dirt <log> <seconds> budget|any: a dirt script (CheckSimDirt)
//        test_clap_host <plugin binary> --state-udp <port> <variable>: saved state does not
//        turn UDP on without the port's variable (CheckStateUdp); run without the variable set
// The plugin's UDP port variable must be set to <udp port>, which turns UDP on at init.
//
// The cases file holds the language's code for each check, as "[name]" lines followed by code:
//   expr, expr_out   an expression and text its reply contains
//   error            code that fails
//   note             one note: key 60, velocity 100, 500 ms
//   voices           two concurrent voices from time 0: key 60 for 500 ms, key 64 for 1000 ms
//   forever          a loop of notes that never ends
//   busy             optional: a loop that neither sends nor sleeps, for languages whose Stop
//                    interrupts any code
//   live_voice       a voice, or a loop, that plays key 72 forever

#include <clap/clap.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#ifdef __APPLE__
#include <AudioToolbox/AudioWorkInterval.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#endif
#include <cerrno>
#include <dlfcn.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace {

int gFailures = 0;
int gPort = 0;
const double kRate = 48000.;
const uint32_t kBlock = 512;
const long long kBeatFrames = 24000; // at 120 BPM
uint32_t gAudioChannels = 0;         // of the plugin's output port; 0 for a note effect

// Sleeps until the next block is due. A late block restarts the schedule, as a device drops
// the time of an xrun: back-to-back catch-up blocks would outrun the lookahead in no real time.
void Pace(std::chrono::steady_clock::time_point& due)
{
	due = std::max(due + std::chrono::microseconds((long long)(kBlock * 1e6 / kRate)), std::chrono::steady_clock::now());
	std::this_thread::sleep_until(due);
}

void check(bool ok, const std::string& what)
{
	printf("%s: %s\n", ok ? "PASS" : "FAIL", what.c_str());
	if (!ok) ++gFailures;
}

// A check of when events land in real time, which a slow shared machine misses:
// CLAP_TEST_NO_REALTIME=1 skips it.
void checkTiming(bool ok, const std::string& what)
{
	const char* off = getenv("CLAP_TEST_NO_REALTIME");
	if (off && !strcmp(off, "1")) printf("SKIP: timing, %s\n", what.c_str());
	else check(ok, what);
}

std::map<std::string, std::string> ReadCases(const char* path)
{
	std::map<std::string, std::string> cases;
	std::ifstream in(path);
	std::string line, name;
	while (std::getline(in, line)) {
		if (line.size() > 2 && line.front() == '[' && line.back() == ']') {
			name = line.substr(1, line.size() - 2);
			cases[name];
		} else if (!name.empty()) {
			cases[name] += line + "\n";
		}
	}
	for (auto& [k, v] : cases) {
		while (!v.empty() && v.back() == '\n') v.pop_back();
	}
	return cases;
}

const clap_plugin_entry_t* LoadEntry(const char* path)
{
#ifdef _WIN32
	HMODULE lib = LoadLibraryA(path);
	return lib ? (const clap_plugin_entry_t*)GetProcAddress(lib, "clap_entry") : nullptr;
#else
	void* lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
	if (!lib) fprintf(stderr, "dlopen: %s\n", dlerror());
	return lib ? (const clap_plugin_entry_t*)dlsym(lib, "clap_entry") : nullptr;
#endif
}

const clap_host_t kHost = {
	CLAP_VERSION_INIT,
	nullptr,
	"test_clap_host",
	"midi-langs",
	"",
	"1.0",
	[](const clap_host_t*, const char*) -> const void* { return nullptr; },
	[](const clap_host_t*) {},
	[](const clap_host_t*) {},
	[](const clap_host_t*) {},
};

// --- UDP ------------------------------------------------------------------

struct Udp {
	Udp()
	{
		fd = socket(AF_INET, SOCK_DGRAM, 0);
		addr.sin_family = AF_INET;
		addr.sin_port = htons((uint16_t)gPort);
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	}
	~Udp()
	{
#ifdef _WIN32
		closesocket(fd);
#else
		close(fd);
#endif
	}

	void send(const std::string& code) { sendto(fd, code.data(), (int)code.size(), 0, (sockaddr*)&addr, sizeof(addr)); }

	// The reply, or "" if none arrives within ms.
	std::string receive(int ms)
	{
#ifdef _WIN32
		DWORD timeout = ms;
#else
		timeval timeout{ms / 1000, (ms % 1000) * 1000};
#endif
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout));
		char buf[65536];
		int n;
#ifdef _WIN32
		n = (int)recv(fd, buf, sizeof(buf), 0);
#else
		// Linux fails a recv with SO_RCVTIMEO with EINTR on any handled signal, even with SA_RESTART
		while ((n = (int)recv(fd, buf, sizeof(buf), 0)) < 0 && errno == EINTR) {}
		if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) fprintf(stderr, "udp receive: %s\n", strerror(errno));
#endif
		return n > 0 ? std::string(buf, n) : std::string();
	}

#ifdef _WIN32
	SOCKET fd;
#else
	int fd;
#endif
	sockaddr_in addr{};
};

std::string Eval(const std::string& code)
{
	Udp udp;
	udp.send(code);
	return udp.receive(15000);
}

// --- processing -------------------------------------------------------------

struct Event {
	long long frame; // absolute: block start + offset
	uint8_t data[3];
};

struct Events {
	std::vector<Event> list;
	std::vector<Event> others; // the messages that are not notes, such as CC
	std::vector<float> audio; // the first channel's output, with an audio port
	long long blockStart = 0;
	bool sorted = true;
	uint32_t last = 0;
};

// tests/noalloc.c's counter when inserted (hosts/clap/noalloc): process() must not
// allocate, free or lock; the host's own callbacks are not counted
#ifndef _WIN32
void (*gArm)(int) = (void (*)(int))dlsym(RTLD_DEFAULT, "noalloc_arm");
int (*gHits)(void) = (int (*)(void))dlsym(RTLD_DEFAULT, "noalloc_hits");
#else
void (*gArm)(int) = nullptr;
int (*gHits)(void) = nullptr;
#endif

const clap_output_events_t* MakeOut(Events& events)
{
	static clap_output_events_t out;
	out.ctx = &events;
	out.try_push = [](const clap_output_events_t* o, const clap_event_header_t* h) {
		auto* ev = static_cast<Events*>(o->ctx);
		struct Unarmed {
			Unarmed() { if (gArm) gArm(0); }
			~Unarmed() { if (gArm) gArm(1); }
		} unarmed;
		if (h->type != CLAP_EVENT_MIDI || h->space_id != CLAP_CORE_EVENT_SPACE_ID) return false;
		const auto* midi = reinterpret_cast<const clap_event_midi_t*>(h);
		if (h->time < ev->last || h->time >= kBlock) ev->sorted = false;
		// The checks are about notes; a language may add program and control changes.
		const uint8_t status = midi->data[0] & 0xF0;
		if (status != 0x80 && status != 0x90) {
			ev->others.push_back({ev->blockStart + h->time, {midi->data[0], midi->data[1], midi->data[2]}});
			return true;
		}
		ev->last = h->time;
		ev->list.push_back({ev->blockStart + h->time, {midi->data[0], midi->data[1], midi->data[2]}});
		return true;
	};
	out.ctx = &events;
	return &out;
}

const clap_input_events_t kNoInput = {
	nullptr,
	[](const clap_input_events_t*) -> uint32_t { return 0; },
	[](const clap_input_events_t*, uint32_t) -> const clap_event_header_t* { return nullptr; },
};

// Events for a block's input, in time order.
struct Input {
	std::vector<const clap_event_header_t*> list;
};

const clap_input_events_t* MakeIn(const Input& input)
{
	static clap_input_events_t in;
	in.ctx = const_cast<Input*>(&input);
	in.size = [](const clap_input_events_t* i) { return (uint32_t)static_cast<Input*>(i->ctx)->list.size(); };
	in.get = [](const clap_input_events_t* i, uint32_t k) { return static_cast<Input*>(i->ctx)->list[k]; };
	return &in;
}

// Processes one block. beat < 0 means no transport; playing selects the transport's play flag.
void Process(const clap_plugin_t* plugin, Events& events, double beat, bool playing, const Input* input = nullptr)
{
	clap_event_transport_t tr{};
	tr.header.size = sizeof(tr);
	tr.header.type = CLAP_EVENT_TRANSPORT;
	tr.flags = CLAP_TRANSPORT_HAS_TEMPO | CLAP_TRANSPORT_HAS_BEATS_TIMELINE | CLAP_TRANSPORT_HAS_TIME_SIGNATURE
	           | (playing ? CLAP_TRANSPORT_IS_PLAYING : 0);
	tr.song_pos_beats = (clap_beattime)std::llround(beat * CLAP_BEATTIME_FACTOR);
	tr.tempo = 120.;
	tr.tsig_num = 4;
	tr.tsig_denom = 4;
	clap_process_t process{};
	process.frames_count = kBlock;
	process.steady_time = -1;
	process.transport = beat < 0 ? nullptr : &tr;
	process.in_events = input ? MakeIn(*input) : &kNoInput;
	process.out_events = MakeOut(events);
	std::vector<float> channels(gAudioChannels * kBlock);
	std::vector<float*> data;
	for (uint32_t c = 0; c < gAudioChannels; ++c) data.push_back(&channels[c * kBlock]);
	clap_audio_buffer_t port{};
	port.data32 = data.data();
	port.channel_count = gAudioChannels;
	if (gAudioChannels) {
		process.audio_outputs = &port;
		process.audio_outputs_count = 1;
	}
	events.last = 0;
	if (gArm) gArm(1);
	plugin->process(plugin, &process);
	if (gArm) gArm(0);
	events.audio.insert(events.audio.end(), channels.begin(), channels.begin() + (gAudioChannels ? kBlock : 0));
	events.blockStart += kBlock;
}

// Renders `blocks` blocks with the transport playing from `beat`.
Events Play(const clap_plugin_t* plugin, double beat, int blocks)
{
	Events events;
	for (int b = 0; b < blocks; ++b) Process(plugin, events, beat + b * kBlock / (double)kBeatFrames, true);
	return events;
}

bool Is(const Event& e, long long frame, uint8_t status, uint8_t key)
{
	return e.frame == frame && e.data[0] == status && e.data[1] == key;
}

std::string Describe(const Events& events)
{
	std::ostringstream s;
	for (const Event& e : events.list) {
		char buf[48];
		snprintf(buf, sizeof(buf), " %02x %d @%lld", e.data[0], e.data[1], e.frame);
		s << buf;
	}
	return s.str();
}

// --- state ------------------------------------------------------------------

struct Buffer {
	std::string data;
	size_t pos = 0;
};

bool SaveState(const clap_plugin_t* plugin, std::string& data)
{
	auto* state = (const clap_plugin_state_t*)plugin->get_extension(plugin, CLAP_EXT_STATE);
	Buffer buf;
	clap_ostream_t os{&buf, [](const clap_ostream_t* s, const void* p, uint64_t n) -> int64_t {
		((Buffer*)s->ctx)->data.append((const char*)p, n);
		return (int64_t)n;
	}};
	bool ok = state && state->save(plugin, &os);
	data = buf.data;
	return ok;
}

bool LoadState(const clap_plugin_t* plugin, const std::string& data)
{
	auto* state = (const clap_plugin_state_t*)plugin->get_extension(plugin, CLAP_EXT_STATE);
	Buffer buf{data, 0};
	clap_istream_t is{&buf, [](const clap_istream_t* s, void* p, uint64_t n) -> int64_t {
		Buffer* b = (Buffer*)s->ctx;
		size_t k = std::min<size_t>(n, b->data.size() - b->pos);
		memcpy(p, b->data.data() + b->pos, k);
		b->pos += k;
		return (int64_t)k;
	}};
	return state && state->load(plugin, &is);
}

// Version 1, flags, empty text, empty clip.
std::string EmptyState(char flags)
{
	std::string s;
	s += '\x01';
	s += flags;
	s.append(8, '\0');                // text length
	s.append(8, '\0');                // event count
	s.append(8, '\0');                // clip length 0.0
	return s;
}

void SetOffline(const clap_plugin_t* plugin, bool offline)
{
	auto* render = (const clap_plugin_render_t*)plugin->get_extension(plugin, CLAP_EXT_RENDER);
	check(render && render->set(plugin, offline ? CLAP_RENDER_OFFLINE : CLAP_RENDER_REALTIME),
	      offline ? "render mode offline" : "render mode realtime");
}

// --- checks -------------------------------------------------------------------

void CheckDescriptor(const clap_plugin_factory_t* factory)
{
	const clap_plugin_descriptor_t* desc = factory->get_plugin_descriptor(factory, 0);
	bool noteEffect = false, instrument = false;
	for (const char* const* f = desc->features; f && *f; ++f) {
		noteEffect |= !strcmp(*f, CLAP_PLUGIN_FEATURE_NOTE_EFFECT);
		instrument |= !strcmp(*f, CLAP_PLUGIN_FEATURE_INSTRUMENT);
	}
	check(noteEffect, "descriptor lists the note-effect feature");
	if (instrument) printf("instrument: audio checks on\n");
	check(desc->version && desc->version[0], "descriptor has a version");
}

void CheckPorts(const clap_plugin_t* plugin)
{
	// A note effect has no audio ports; an instrument one main output.
	auto* audio = (const clap_plugin_audio_ports_t*)plugin->get_extension(plugin, CLAP_EXT_AUDIO_PORTS);
	check(audio && audio->count(plugin, true) == 0 && audio->count(plugin, false) <= 1, "no audio input, one output at most");
	clap_audio_port_info_t port{};
	if (audio && audio->count(plugin, false) == 1) {
		check(audio->get(plugin, 0, false, &port) && (port.flags & CLAP_AUDIO_PORT_IS_MAIN) && port.channel_count > 0,
		      "the audio output is a main port");
		gAudioChannels = port.channel_count;
	}
	// One note output; an instrument also takes notes, as CLAP events or MIDI.
	auto* notes = (const clap_plugin_note_ports_t*)plugin->get_extension(plugin, CLAP_EXT_NOTE_PORTS);
	clap_note_port_info_t info{};
	const uint32_t inputs = gAudioChannels ? 1 : 0;
	check(notes && notes->count(plugin, true) == inputs && notes->count(plugin, false) == 1,
	      "one note output, and a note input if an instrument");
	check(notes && notes->get(plugin, 0, false, &info) && info.supported_dialects == CLAP_NOTE_DIALECT_MIDI,
	      "the note output speaks MIDI");
	if (inputs)
		check(notes->get(plugin, 0, true, &info) && (info.supported_dialects & CLAP_NOTE_DIALECT_CLAP)
		          && (info.supported_dialects & CLAP_NOTE_DIALECT_MIDI),
		      "the note input takes CLAP notes and MIDI");
}

clap_event_note_t Note(uint16_t type, uint32_t time, int16_t key, double velocity)
{
	clap_event_note_t e{};
	e.header.size = sizeof(e);
	e.header.time = time;
	e.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
	e.header.type = type;
	e.note_id = -1;
	e.port_index = 0;
	e.channel = 0;
	e.key = key;
	e.velocity = velocity;
	return e;
}

clap_event_midi_t Midi(uint32_t time, uint8_t status, uint8_t key, uint8_t vel)
{
	clap_event_midi_t e{};
	e.header.size = sizeof(e);
	e.header.time = time;
	e.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
	e.header.type = CLAP_EVENT_MIDI;
	e.data[0] = status;
	e.data[1] = key;
	e.data[2] = vel;
	return e;
}

// The index of the first sample from `from` whose being nonzero is `nonzero`, or -1.
long long FirstWhere(const std::vector<float>& audio, size_t from, bool nonzero)
{
	for (size_t i = from; i < audio.size(); ++i)
		if ((audio[i] != 0.f) == nonzero) return (long long)i;
	return -1;
}

// The plugin's notes play its own voices too, from the frames they are sent at.
void CheckAudio(const clap_plugin_t* plugin, std::map<std::string, std::string>& cases)
{
	if (!gAudioChannels || !cases.count("audio")) {
		printf("SKIP: notes play the plugin's voices (no audio port or no [audio] case)\n");
		return;
	}
	std::string reply = Eval(cases["audio"]);
	check(reply.find("error") == std::string::npos, "the [audio] case evaluates: " + reply);
	Events silent = Play(plugin, 0., 4);
	check(FirstWhere(silent.audio, 0, true) < 0, "silent without notes");

	// The host's notes play the voices from their frames: a CLAP note, ended by MIDI, then the reverse.
	Events in;
	const clap_event_note_t noteOn = Note(CLAP_EVENT_NOTE_ON, 100, 69, 1.0), noteOff = Note(CLAP_EVENT_NOTE_OFF, 30, 60, 0.);
	const clap_event_midi_t midiOff = Midi(50, 0x80, 69, 0), midiOn = Midi(10, 0x90, 60, 64);
	const Input blocks[4] = {{{&noteOn.header}}, {{&midiOff.header}}, {{&midiOn.header}}, {{&noteOff.header}}};
	for (const Input& b : blocks) Process(plugin, in, -1., false, &b);
	const long long a = FirstWhere(in.audio, 0, true), b = FirstWhere(in.audio, (size_t)std::max(a, 0LL), false);
	const long long c = FirstWhere(in.audio, (size_t)std::max(b, 0LL), true), d = FirstWhere(in.audio, (size_t)std::max(c, 0LL), false);
	check(a == 100 && in.audio[100] == 1.f && b == kBlock + 50,
	      "a CLAP note-on sounds from its frame, at its velocity, to a MIDI note-off: " + std::to_string(a) + " to " + std::to_string(b));
	check(c == 2 * kBlock + 10 && in.audio[c] == 64.f / 127.f && d == 3 * kBlock + 30,
	      "a MIDI note-on sounds to a CLAP note-off: " + std::to_string(c) + " to " + std::to_string(d));
	reply = Eval(cases["note"]);
	check(reply.find("clip: ") != std::string::npos, "note becomes a clip: " + reply);
	Events ev = Play(plugin, 0., (int)(2 * kBeatFrames / kBlock));
	const long long on = FirstWhere(ev.audio, 0, true), off = on < 0 ? -1 : FirstWhere(ev.audio, (size_t)on, false);
	check(on == 0 && off == kBeatFrames,
	      "the note sounds from frame 0 to its note-off at 24000: " + std::to_string(on) + " to " + std::to_string(off));

	// In one block, a host's note at frame 300 and the clip's at frame 0 play in time order:
	// the voices take events in order, so the clip's, if second, would start at 300.
	Events mixed;
	const clap_event_note_t hostOn = Note(CLAP_EVENT_NOTE_ON, 300, 69, 1.0), hostOff = Note(CLAP_EVENT_NOTE_OFF, 0, 69, 0.);
	const Input first{{&hostOn.header}}, second{{&hostOff.header}};
	Process(plugin, mixed, 0., true, &first);
	Process(plugin, mixed, kBlock / (double)kBeatFrames, true, &second);
	const float clip = 100.f / 127.f;
	check(mixed.list.size() == 1 && Is(mixed.list[0], 0, 0x90, 60) && mixed.audio[0] == clip
	          && std::fabs(mixed.audio[300] - (clip + 1.f)) < 1e-6f && mixed.audio[kBlock] == clip,
	      "the host's and the clip's notes in one block sound in time order: " + std::to_string(mixed.audio[0]) + ", "
	          + std::to_string(mixed.audio[300]) + ", " + std::to_string(mixed.audio[kBlock]));
	Events released; // a stopped transport releases the clip's held note
	Process(plugin, released, 2 * kBlock / (double)kBeatFrames, false);

	// Channel 10's notes play voicesOn 10; an off ends the note of its own channel.
	if (cases.count("delay")) {
		reply = Eval(cases["delay"]);
		check(reply.find("error") == std::string::npos, "the [delay] case evaluates: " + reply);
		Events wet = Play(plugin, 0., 16);
		check(FirstWhere(wet.audio, 0, true) >= 0, "the [delay] case sounds");
	}
	if (cases.count("table")) {
		reply = Eval(cases["table"]);
		check(reply.find("error") == std::string::npos, "the [table] case evaluates: " + reply);
		Events wave = Play(plugin, 0., 16);
		check(FirstWhere(wave.audio, 0, true) >= 0, "the [table] case sounds");
	}
	if (cases.count("named")) {
		reply = Eval(cases["named"]);
		check(reply.find("error") == std::string::npos, "the [named] case evaluates: " + reply);
		Events wave = Play(plugin, 0., 16);
		check(FirstWhere(wave.audio, 0, true) >= 0, "the [named] case sounds");
	}
	if (cases.count("zita")) {
		reply = Eval(cases["zita"]);
		check(reply.find("error") == std::string::npos, "the [zita] case evaluates: " + reply);
		Events wave = Play(plugin, 0., 16);
		check(FirstWhere(wave.audio, 0, true) >= 0, "the [zita] case sounds");
	}
	if (cases.count("kernel")) {
		const char* cc = getenv("CC");
		reply = Eval(cases["kernel"]);
		if (cc && strstr(cc, "nonexistent")) {
			check(reply.find("C compiler") != std::string::npos, "without a C compiler, a kernel says so: " + reply);
		} else {
			check(reply.find("kernels loaded") != std::string::npos, "the [kernel] case loads: " + reply);
			reply = Eval(cases["kernel_sig"]);
			check(reply.find("error") == std::string::npos && reply.find("not playing") == std::string::npos, "the [kernel_sig] case plays: " + reply);
			const auto level = [&] {
				Play(plugin, 0., 4); // the swap
				Events e = Play(plugin, 0., 4);
				return e.audio.back();
			};
			check(fabsf(level() - 0.25f) < 1e-5f, "a new kernel sounds");
			reply = Eval(cases["kernel_new"]);
			check(reply.find("kernels loaded") != std::string::npos, "a kernel is replaced: " + reply);
			check(fabsf(level() - 0.125f) < 1e-5f, "sig plays the replaced kernel with no evaluation");
			reply = Eval(cases["kernel_bad"]);
			check(reply.find("kernels loaded") == std::string::npos && reply.find("not safe") != std::string::npos, "a kernel that allocates is refused: " + reply);
			check(reply.find("<kernel>") != std::string::npos, "its message names the paragraph: " + reply);
			check(fabsf(level() - 0.125f) < 1e-5f, "a refused kernel leaves the old one playing");
			reply = Eval(cases["kernel_doc"]);
			check(reply.find("kernels loaded") != std::string::npos, "the manual's kernel loads: " + reply);
			reply = Eval(cases["kernel_doc_sig"]);
			check(reply.find("error") == std::string::npos && reply.find("not playing") == std::string::npos, "the manual's sig plays: " + reply);
			// An unchanged kernel evaluated again keeps its address, so its node keeps counting.
			reply = Eval(cases["kernel_count"]);
			check(reply.find("kernels loaded") != std::string::npos, "the [kernel_count] case loads: " + reply);
			Eval(cases["kernel_count_sig"]);
			const float before = level();
			reply = Eval(cases["kernel_count"]);
			check(reply.find("kernels loaded") != std::string::npos, "an unchanged kernel loads again: " + reply);
			const float later = level();
			check(later > before, "an unchanged kernel keeps its state: " + std::to_string(before) + " then " + std::to_string(later));
		}
	}
	if (cases.count("drone")) {
		// A host's reset leaves `sig` playing, since a host may reset at any time. The editor's
		// Stop silences it, until it is evaluated again.
		reply = Eval(cases["drone"]);
		check(reply.find("error") == std::string::npos, "the [drone] case evaluates: " + reply);
		check(FirstWhere(Play(plugin, 0., 16).audio, 0, true) >= 0, "a sig without notes sounds");
		plugin->reset(plugin);
		check(FirstWhere(Play(plugin, 0., 16).audio, 0, true) >= 0, "a host's reset leaves sig playing");
		struct EditorStop { void (*stop)(const clap_plugin_t*); };
		auto* stop = (const EditorStop*)plugin->get_extension(plugin, "funk.editor-stop");
		check(stop != nullptr, "the plugin has the editor's Stop");
		if (stop) stop->stop(plugin);
		bool silent = false;
		for (int i = 0; i < 200 && !silent; i++) {
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
			Events e = Play(plugin, 0., 16);
			silent = FirstWhere(e.audio, 0, true) < 0;
		}
		check(silent, "the editor's Stop silences sig");
		reply = Eval(cases["drone"]);
		check(FirstWhere(Play(plugin, 0., 16).audio, 0, true) >= 0, "evaluating sig again plays it");
	}
	if (!cases.count("channels")) return;
	reply = Eval(cases["channels"]);
	check(reply.find("error") == std::string::npos, "the [channels] case evaluates: " + reply);
	Events ch;
	const clap_event_midi_t on10 = Midi(20, 0x99, 60, 127), on1 = Midi(40, 0x90, 60, 127), off1 = Midi(60, 0x80, 60, 0),
	                        off10 = Midi(80, 0x89, 60, 0);
	const Input notes{{&on10.header, &on1.header, &off1.header, &off10.header}};
	Process(plugin, ch, -1., false, &notes);
	check(ch.audio[20] == 2.f && ch.audio[40] == 3.f && ch.audio[60] == 2.f && ch.audio[80] == 0.f,
	      "channel 10 plays its own voices, and each off ends its channel's note: " + std::to_string(ch.audio[20]) + ", "
	          + std::to_string(ch.audio[40]) + ", " + std::to_string(ch.audio[60]) + ", " + std::to_string(ch.audio[80]));
}

void CheckEval(std::map<std::string, std::string>& cases)
{
	std::string reply = Eval(cases["expr"]);
	check(reply.find(cases["expr_out"]) != std::string::npos, "expression reply contains its value: " + reply);
	reply = Eval(cases["error"]);
	check(reply.find("error") != std::string::npos, "error reply: " + reply);
}

void CheckClip(const clap_plugin_t* plugin, std::map<std::string, std::string>& cases)
{
	std::string reply = Eval(cases["note"]);
	check(reply.find("clip: ") != std::string::npos && reply.find(", 4 beats") != std::string::npos,
	      "note becomes a one-bar clip: " + reply);
	// Two bars: the clip loops after 4 beats.
	Events ev = Play(plugin, 0., (int)(8 * kBeatFrames / kBlock));
	check(ev.sorted, "events are sorted within each block");
	check(ev.list.size() == 4 && Is(ev.list[0], 0, 0x90, 60) && ev.list[0].data[2] == 100
	          && Is(ev.list[1], kBeatFrames, 0x80, 60) && Is(ev.list[2], 4 * kBeatFrames, 0x90, 60)
	          && Is(ev.list[3], 5 * kBeatFrames, 0x80, 60),
	      "clip plays on frames 0, 24000 and loops at 96000:" + Describe(ev));

	// Tempo follows the host: the transport position, not the frame count, places events.
	Events late = Play(plugin, 2., 2);
	check(late.list.empty(), "nothing plays between the note and the loop:" + Describe(late));

	reply = Eval(cases["voices"]);
	check(reply.find("clip: ") != std::string::npos && reply.find(", 4 beats") != std::string::npos,
	      "voices become one clip: " + reply);
	ev = Play(plugin, 0., (int)(2 * kBeatFrames / kBlock) + 2);
	check(ev.list.size() == 4 && Is(ev.list[0], 0, 0x90, 60) && Is(ev.list[1], 0, 0x90, 64)
	          && Is(ev.list[2], kBeatFrames, 0x80, 60) && Is(ev.list[3], 2 * kBeatFrames, 0x80, 64),
	      "voices play concurrently from frame 0:" + Describe(ev));

	// Stopping the transport with a note held releases it; a stopped transport plays nothing.
	ev = Play(plugin, 0., 4);
	Events stopped;
	Process(plugin, stopped, 4 * kBlock / (double)kBeatFrames, false);
	Process(plugin, stopped, 4 * kBlock / (double)kBeatFrames, false);
	check(stopped.list.size() == 2 && Is(stopped.list[0], 0, 0x80, 60) && Is(stopped.list[1], 0, 0x80, 64),
	      "transport stop releases held notes:" + Describe(stopped));

	reply = Eval(cases["forever"]);
	check(reply.find("stopped") != std::string::npos, "a clip that never ends is cut off: " + reply);

	// A control pattern's clip, as SuperDirt's MIDI target plays it: the CC and program change before
	// the note, at velocity 50 from amp's 0.4, ending 1 ms early.
	if (!cases.count("controls")) return;
	reply = Eval(cases["controls"]);
	check(reply.find("clip: 4 events, 4 beats") != std::string::npos, "controls become a clip: " + reply);
	ev = Play(plugin, 0., (int)(2 * kBeatFrames / kBlock));
	check(ev.others.size() == 2 && Is(ev.others[0], 0, 0xB0, 74) && ev.others[0].data[2] == 64 && Is(ev.others[1], 0, 0xC0, 3)
	          && ev.list.size() == 2 && Is(ev.list[0], 0, 0x90, 60) && ev.list[0].data[2] == 50
	          && Is(ev.list[1], kBeatFrames * 499 / 500, 0x80, 60),
	      "a control pattern plays its CC, program and note:" + Describe(ev) + " and " + std::to_string(ev.others.size()) + " others");

	// Slots (lib/stream.fk): as a clip, each change renders one cycle of every slot.
	if (cases.count("slot") && cases.count("slot2") && cases.count("slot_mute")) {
		reply = Eval(cases["slot"]);
		ev = Play(plugin, 0., (int)(3 * kBeatFrames / kBlock)); // past d2's note-off, before the loop
		check(reply.find("clip: ") != std::string::npos && !ev.list.empty() && Is(ev.list[0], 0, 0x90, 60),
		      "d1 becomes a clip: " + reply + Describe(ev));
		reply = Eval(cases["slot2"]);
		ev = Play(plugin, 0., (int)(3 * kBeatFrames / kBlock)); // past d2's note-off, before the loop
		check(ev.list.size() == 4 && Is(ev.list[0], 0, 0x90, 60) && Is(ev.list[2], kBeatFrames, 0x90, 67),
		      "d2 plays beside d1: " + reply + Describe(ev));
		reply = Eval(cases["slot_mute"]);
		ev = Play(plugin, 0., (int)(3 * kBeatFrames / kBlock)); // past d2's note-off, before the loop
		check(ev.list.size() == 2 && Is(ev.list[0], kBeatFrames, 0x90, 67), "mute 1 leaves d2: " + reply + Describe(ev));
		Eval("unmuteAll ()");
		Eval("hush ()");
		if (cases.count("slot_once")) { // each clip plays only the newest
			reply = Eval(cases["slot_once"]);
			check(reply.find("clip: 2 events") != std::string::npos, "once becomes a clip: " + reply);
			reply = Eval(cases["slot_once"]);
			check(reply.find("clip: 2 events") != std::string::npos, "an earlier once has expired: " + reply);
		}
	} else {
		printf("SKIP: slots (no [slot], [slot2] and [slot_mute] cases)\n");
	}

	// the plugin's controls (docs/dev/controls-in.md): _cps is 0.5, a 2 s cycle, so 1 s is half a cycle
	if (!cases.count("sec")) return;
	reply = Eval(cases["sec"]);
	ev = Play(plugin, 0., (int)(2 * kBeatFrames / kBlock));
	check(!ev.list.empty() && Is(ev.list[0], 0, 0x90, 50), "sec reads the plugin's _cps:" + Describe(ev) + " after " + reply);
}

// A control pattern's parameters reach the plugin's voices, and its sample events d.kit's named
// controls, through the language's internal messages, which the host never sees.
void CheckParams(const clap_plugin_t* plugin, std::map<std::string, std::string>& cases)
{
	if (!gAudioChannels || !cases.count("params_sig") || !cases.count("params") || !cases.count("trigger_sig") || !cases.count("trigger")) {
		printf("SKIP: control parameters on the voices (no audio port or no [params] cases)\n");
		return;
	}
	std::string reply = Eval(cases["params_sig"]);
	check(reply.find("error") == std::string::npos, "the [params_sig] case evaluates: " + reply);
	reply = Eval(cases["params"]);
	check(reply.find("clip: ") != std::string::npos, "params become a clip: " + reply);
	Events ev = Play(plugin, 0., 2);
	const float want = 50.f / 127.f * 0.5f;
	check(ev.others.empty() && ev.audio.size() > 10 && std::fabs(ev.audio[0] - want) < 1e-6f && std::fabs(ev.audio[10] - want) < 1e-6f,
	      "a voice reads its event's level: " + std::to_string(ev.audio.empty() ? -1.f : ev.audio[0]) + " of " + std::to_string(want)
	          + ", " + std::to_string(ev.others.size()) + " other messages out");
	reply = Eval(cases["trigger_sig"]);
	check(reply.find("error") == std::string::npos, "the [trigger_sig] case evaluates: " + reply);
	reply = Eval(cases["trigger"]);
	ev = Play(plugin, 0., 2);
	// the last clip's note-off may go out as this one starts; no note-on does
	bool noteOn = false;
	for (const Event& e : ev.list) noteOn |= (e.data[0] & 0xF0) == 0x90;
	check(ev.others.empty() && !noteOn && ev.audio.size() > 10 && std::fabs(ev.audio[10] - 2.0736f) < 1e-5f,
	      "a sample event sets its controls, level 1.2^4, and sends no MIDI: " + std::to_string(ev.audio.empty() ? -1.f : ev.audio[10]));
	// an event of dirt's templates (docs/dev/dirt-sound.md): a synth of 0.5, on orbit 0, which sig reads,
	// at SuperDirt's level: amp 0.4
	if (cases.count("events_sig") && cases.count("events_dirt") && cases.count("events")) {
		reply = Eval(cases["events_sig"]) + Eval(cases["events_dirt"]);
		check(reply.find("error") == std::string::npos && reply.find("not playing") == std::string::npos, "the [events] cases evaluate: " + reply);
		reply = Eval(cases["events"]);
		ev = Play(plugin, 0., 2);
		noteOn = false;
		for (const Event& e : ev.list) noteOn |= (e.data[0] & 0xF0) == 0x90;
		check(ev.others.empty() && !noteOn && ev.audio.size() > 10 && std::fabs(ev.audio[10] - 0.2f) < 1e-6f,
		      "a synth's event plays from its template, through dirt_gate: " + std::to_string(ev.audio.empty() ? -1.f : ev.audio[10]));
		// The editor's Stop ends dirt's events: silencing sig alone left the orbits playing as they are
		struct EditorStop { void (*stop)(const clap_plugin_t*); };
		auto* stop = (const EditorStop*)plugin->get_extension(plugin, "funk.editor-stop");
		if (stop && cases.count("events_long")) {
			Eval(cases["events_long"]);
			check(FirstWhere(Play(plugin, 0., 4).audio, 0, true) >= 0, "a 60 s event sounds");
			stop->stop(plugin);
			bool silent = false;
			for (int i = 0; i < 200 && !silent; i++) {
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
				silent = FirstWhere(Play(plugin, 1., 16).audio, 0, true) < 0;
			}
			check(silent, "the editor's Stop ends dirt's events");
		}
	}
	Eval(cases["audio"]); // the sig the later checks expect
}

// Controls from outside a pattern (docs/dev/controls-in.md): with [controls_in]'s sources, an OSC
// /ctrl, a CC from the host's input and a parameter reach [controls_read]'s cF; the parameters
// show as "p1" to "p16", 0 to 1.
void CheckControlsIn(const clap_plugin_t* plugin, std::map<std::string, std::string>& cases)
{
	auto* params = (const clap_plugin_params_t*)plugin->get_extension(plugin, CLAP_EXT_PARAMS);
	clap_param_info_t info{};
	check(params && params->count(plugin) == 16 && params->get_info(plugin, 0, &info) && !strcmp(info.name, "p1") && info.max_value == 1.,
	      "16 parameters, p1 first");
	if (!params || !gAudioChannels || !cases.count("controls_in") || !cases.count("controls_read")) {
		printf("SKIP: controls in (no audio port or no [controls_in] cases)\n");
		return;
	}
	std::string reply = Eval(cases["controls_in"]);
	check(reply.find("error") == std::string::npos && reply.find("cannot") == std::string::npos, "the sources bind: " + reply);
	// /ctrl "x" 0.5, as Tidal's listener takes it, to the port [controls_in] names
	const unsigned char ctrl[] = {'/', 'c', 't', 'r', 'l', 0, 0, 0, ',', 's', 'f', 0, 'x', 0, 0, 0, 0x3f, 0, 0, 0};
	const int fd = socket(AF_INET, SOCK_DGRAM, 0);
	sockaddr_in to{};
	to.sin_family = AF_INET;
	to.sin_port = htons(57296);
	to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	sendto(fd, (const char*)ctrl, sizeof ctrl, 0, (sockaddr*)&to, sizeof to);
	close(fd);
	// a CC on channel 2 and p3 from the host
	const clap_event_midi_t cc = Midi(0, 0xB1, 21, 127);
	clap_event_param_value_t p3{};
	p3.header = {sizeof p3, 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_PARAM_VALUE, 0};
	p3.param_id = 2, p3.note_id = p3.port_index = p3.channel = p3.key = -1, p3.value = 0.25;
	const Input in{{&cc.header, &p3.header}};
	Events ev;
	Process(plugin, ev, -1., false, &in);
	double v = 0;
	check(params->get_value(plugin, 2, &v) && v == 0.25, "the host reads p3 back");
	std::this_thread::sleep_for(std::chrono::milliseconds(20));
	reply = Eval(cases["controls_read"]);
	ev = Play(plugin, 0., (int)(4 * kBeatFrames / kBlock));
	std::vector<int> keys;
	for (const auto& e : ev.list)
		if ((e.data[0] & 0xF0) == 0x90) keys.push_back(e.data[1]);
	check(keys == std::vector<int>({50, 100, 100, 0, 25}), "OSC, CC and a parameter reach cF:" + Describe(ev) + " after " + reply);
	plugin->reset(plugin); // the clip's last note-off, then nothing
	Play(plugin, 0., 1);
}

void CheckStop(const clap_plugin_t* plugin, std::map<std::string, std::string>& cases)
{
	if (!cases.count("busy")) {
		plugin->reset(plugin);
		Play(plugin, 0., 1);
		printf("SKIP: stop ends a busy evaluation (no [busy] case)\n");
		return;
	}
	Udp udp;
	udp.send(cases["busy"]);
	std::this_thread::sleep_for(std::chrono::milliseconds(300));
	plugin->reset(plugin); // what the editor's Stop does
	std::string reply = udp.receive(5000);
	check(reply.find("stopped") != std::string::npos, "stop ends a busy evaluation: " + reply);
	Events ev = Play(plugin, 0., 4);
	check(ev.list.empty(), "stop silences the clip:" + Describe(ev));
}

void CheckState(const clap_plugin_t* plugin, std::map<std::string, std::string>& cases, std::string& saved)
{
	const std::string reply = Eval(cases["note"]);
	check(reply.find("clip: ") != std::string::npos, "evaluation after a stop makes a clip: " + reply);
	Play(plugin, 0., 1); // the audio thread takes the new clip
	check(SaveState(plugin, saved) && saved.size() > 10, "state save");
	check(saved[1] == 1, "state saves UDP on, wrap on, clip mode");
	check(LoadState(plugin, saved), "state load");
	std::string again;
	check(SaveState(plugin, again) && again == saved, "state round trip");
	check(!LoadState(plugin, saved.substr(0, saved.size() - 3)), "truncated state is rejected");
	// reset runs on the audio thread, so the evaluator clears the saved clip when it next wakes
	plugin->reset(plugin);
	std::string stopped;
	const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (SaveState(plugin, stopped) && stopped.size() >= saved.size() && std::chrono::steady_clock::now() < give_up)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	check(stopped.size() < saved.size(), "a host's reset clears the saved clip");
	check(LoadState(plugin, saved), "state load after a reset");
	// A load straight after a reset keeps its clip once the evaluator wakes.
	plugin->reset(plugin);
	check(LoadState(plugin, saved), "state load straight after a reset");
	std::this_thread::sleep_for(std::chrono::milliseconds(200));
	std::string kept;
	check(SaveState(plugin, kept) && kept == saved, "a load straight after a reset keeps its clip");
}

void CheckLive(const clap_plugin_t* plugin, std::map<std::string, std::string>& cases)
{
	check(LoadState(plugin, EmptyState(1 | 4)), "load state with Live on");
	SetOffline(plugin, true);
	Events released; // switching mode releases the clip's held note
	Process(plugin, released, -1., false);

	// The evaluation waits for the frames it plays at; the reply comes once the note-off is queued.
	Udp udp;
	udp.send(cases["note"]);
	Events ev;
	std::string reply;
	for (int b = 0; b < 400 && reply.empty(); ++b) {
		Process(plugin, ev, -1., false);
		if (b % 8 == 7) reply = udp.receive(1);
	}
	for (int b = 0; b < 100; ++b) Process(plugin, ev, -1., false);
	check(reply == "ok\n", "live evaluation replies after the note: " + reply);
	check(ev.list.size() == 2 && ev.list[0].data[0] == 0x90 && ev.list[1].data[0] == 0x80
	          && ev.list[1].frame - ev.list[0].frame == kBeatFrames,
	      "live note lasts one beat to the frame:" + Describe(ev));

	// A voice that never ends plays until stopped, then its note is released. In a language
	// without voices it is a loop, which replies only once stopped, so the reply is not awaited.
	Udp liveVoice;
	liveVoice.send(cases["live_voice"]);
	// The datagram may reach the plugin after rendering starts: wait for the first note. By
	// time, not blocks: offline blocks render as fast as the CPU allows, so under load the
	// datagram could come after any number of them.
	Events voice;
	const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (voice.list.empty() && std::chrono::steady_clock::now() < give_up) Process(plugin, voice, -1., false);
	for (int b = 0; b < 200; ++b) Process(plugin, voice, -1., false);
	const size_t played = voice.list.size();
	check(played >= 6, "live voice keeps playing:" + Describe(voice));
	const bool held = !voice.list.empty() && voice.list.back().data[0] == 0x90;
	plugin->reset(plugin);
	Events after;
	for (int b = 0; b < 100; ++b) Process(plugin, after, -1., false);
	check(after.list.size() == (held ? 1u : 0u) && (!held || after.list[0].data[0] == 0x80),
	      "stop ends the voice and releases its note:" + Describe(after));

	// A slot loops in Live mode until hush silences it (lib/stream.fk).
	if (cases.count("live_slot")) {
		Udp slot;
		slot.send(cases["live_slot"]);
		Events looped;
		const auto slot_give_up = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (looped.list.empty() && std::chrono::steady_clock::now() < slot_give_up) Process(plugin, looped, -1., false);
		for (int b = 0; b < 200; ++b) Process(plugin, looped, -1., false);
		check(looped.list.size() >= 6, "d1 loops in Live mode:" + Describe(looped));
		const std::string hushed = Eval("hush ()");
		Events tail, quiet;
		for (int b = 0; b < 100; ++b) Process(plugin, tail, -1., false); // what was queued before the hush
		for (int b = 0; b < 200; ++b) Process(plugin, quiet, -1., false);
		check(hushed == "ok\n" && quiet.list.empty(), "hush silences the slots: " + hushed + Describe(quiet));
		plugin->reset(plugin);
		Process(plugin, tail, -1., false);
	} else {
		printf("SKIP: a slot in Live mode (no [live_slot] case)\n");
	}
	SetOffline(plugin, false);

	// In real time the evaluator runs ahead by the lookahead, so events still land on their frames.
	// An evaluation longer than the lookahead starts its notes later, whole.
	// The reply comes once the note-off is sent: then a beat and a half more, so it plays.
	auto paced = [&](const std::string& code, const std::string& what) {
		Udp rt;
		rt.send(code);
		Events ev;
		std::string reply;
		const long tail = (long)(1.5 * kBeatFrames / kBlock);
		long after = -1; // blocks since the reply
		auto due = std::chrono::steady_clock::now();
		const auto give_up = due + std::chrono::seconds(30);
		while (after < tail && due < give_up) {
			Process(plugin, ev, -1., false);
			if (after >= 0) ++after;
			else if ((reply = rt.receive(1)) != "") after = 0;
			Pace(due);
		}
		check(reply == "ok\n", what + " replies: " + reply);
		check(ev.list.size() == 2, what + " sends its note:" + Describe(ev));
		checkTiming(ev.list.size() == 2 && ev.list[1].frame - ev.list[0].frame == kBeatFrames,
		            what + ": its note lasts one beat to the frame:" + Describe(ev));
	};
	paced(cases["note"], "real-time live evaluation");
	if (cases.count("slow_note")) paced(cases["slow_note"], "real-time live evaluation longer than the lookahead");
	else printf("SKIP: a live evaluation longer than the lookahead (no [slow_note] case)\n");

	// A compile takes longer than the lookahead, and a looping pat must not notice.
	const char* cc_env = getenv("CC");
	if (cases.count("fast_pat") && cases.count("kernel") && !(cc_env && strstr(cc_env, "nonexistent"))) {
		Udp loop;
		loop.send(cases["fast_pat"]);
		// never the same source, or the cache would answer at once
		std::string fresh = cases["kernel"];
		fresh.replace(fresh.find("0.5 *"), 5, "0." + std::to_string(getpid()) + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count() % 100000) + " *");
		Events ev;
		std::string reply, built;
		auto due = std::chrono::steady_clock::now();
		const auto give_up = due + std::chrono::seconds(20);
		bool sent = false;
		long sinceBuild = -1, blocks = 0;
		Udp compile;
		while (sinceBuild < 40 && due < give_up) {
			Process(plugin, ev, -1., false);
			if (!sent && ++blocks > 60) {
				compile.send(fresh);
				sent = true;
			}
			if (sent && built.empty()) built = compile.receive(1);
			if (!built.empty()) ++sinceBuild;
			Pace(due);
		}
		check(built.find("kernels loaded") != std::string::npos, "a kernel compiles while pat loops: " + built);
		long long widest = 0, last = -1;
		int ons = 0;
		for (const Event& e : ev.list) {
			if ((e.data[0] & 0xF0) != 0x90) continue;
			if (last >= 0) widest = std::max(widest, e.frame - last);
			last = e.frame;
			++ons;
		}
		const long long spacing = kBeatFrames / 8;
		check(ons > 10, "pat plays during a compile: " + std::to_string(ons) + " notes");
		checkTiming(widest <= spacing, "pat keeps its time during a compile: " + std::to_string(ons) + " notes, widest gap " + std::to_string(widest) + " of " + std::to_string(spacing) + " frames");
		plugin->reset(plugin);
		Events quiet;
		for (int b = 0; b < 20; ++b) Process(plugin, quiet, -1., false);
	}
}

} // namespace

// Instances share no interpreter. One UDP port serves one instance at a time, so the port
// passes between them through their state's UDP flag.
void CheckInstances(const clap_plugin_factory_t* factory, const char* id, const clap_plugin_t* first)
{
	const clap_plugin_t* second = factory->create_plugin(factory, &kHost, id);
	check(second != nullptr && second->init(second), "a second instance beside the first");
	if (!second) return;
	Eval("inst = 1"); // the first holds the port
	check(LoadState(first, EmptyState(0)) && LoadState(second, EmptyState(1)), "the UDP port passes to the second");
	std::string reply = Eval("inst");
	check(reply.find("error") != std::string::npos, "the second does not see the first's definition: " + reply);
	Eval("inst = 2");
	reply = Eval("inst");
	check(reply.find('2') != std::string::npos && reply.find("error") == std::string::npos, "the second has its own: " + reply);
	// and its own player: the same note sounds through each one's sig
	if (gAudioChannels) {
		check(second->activate(second, kRate, 32, 4096), "the second activates, with a player of its own");
		reply = Eval("sig = voices (\\gate freq -> gate * d.dc 2.0)");
		const clap_event_midi_t on = Midi(10, 0x90, 60, 127), off = Midi(20, 0x80, 60, 0);
		const Input notes{{&on.header, &off.header}};
		Events a, b;
		Process(first, a, -1., false, &notes);
		Process(second, b, -1., false, &notes);
		check(a.audio[10] == 1.f && b.audio[10] == 2.f && a.audio[20] == 0.f && b.audio[20] == 0.f,
		      "each instance plays its own sig: " + std::to_string(a.audio[10]) + ", " + std::to_string(b.audio[10]) + " " + reply);
		second->deactivate(second);
	}
	check(LoadState(second, EmptyState(0)) && LoadState(first, EmptyState(1)), "the port passes back");
	reply = Eval("inst");
	check(reply.find('1') != std::string::npos && reply.find('2') == std::string::npos, "the first keeps its own: " + reply);
	second->destroy(second);
}

// Whether this process can bind 127.0.0.1:port, so no plugin listens there.
bool PortFree(int port)
{
	int fd = (int)socket(AF_INET, SOCK_DGRAM, 0);
	sockaddr_in a = {};
	a.sin_family = AF_INET;
	a.sin_port = htons((uint16_t)port);
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	const bool free = bind(fd, (const sockaddr*)&a, sizeof a) == 0;
#ifdef _WIN32
	closesocket(fd);
#else
	close(fd);
#endif
	return free;
}

// Saved state with the UDP flag does not turn UDP on when the port's variable is unset: a
// project file must not expose an evaluator to every local process. The plugin's own state
// says whether UDP is on, so no other process's port can pass or fail the check. As a
// control, an instance made with the variable set, to port, has it on and holds port. 77, a
// skip, if port is taken already.
int CheckStateUdp(const char* pluginPath, int port, const char* variable)
{
	if (getenv(variable)) {
		fprintf(stderr, "--state-udp: %s must be unset\n", variable);
		return 2;
	}
	if (!PortFree(port)) {
		printf("skipped: port %d is in use\n", port);
		return 77;
	}
	auto udpOn = [](const clap_plugin_t* p) {
		std::string state;
		return SaveState(p, state) && state.size() > 1 && (state[1] & 1);
	};
	const clap_plugin_entry_t* entry = LoadEntry(pluginPath);
	if (!entry || !entry->init(pluginPath)) return 1;
	auto* factory = (const clap_plugin_factory_t*)entry->get_factory(CLAP_PLUGIN_FACTORY_ID);
	const char* id = factory->get_plugin_descriptor(factory, 0)->id;
	const clap_plugin_t* plugin = factory->create_plugin(factory, &kHost, id);
	check(plugin && plugin->init(plugin), "plugin init");
	check(!udpOn(plugin), "UDP is off at init without the variable");
	check(LoadState(plugin, EmptyState(1)), "load state with the UDP flag");
	check(!udpOn(plugin), "the saved UDP flag does not turn UDP on");
	plugin->destroy(plugin);
#ifdef _WIN32
	_putenv_s(variable, std::to_string(port).c_str());
#else
	setenv(variable, std::to_string(port).c_str(), 1);
#endif
	const clap_plugin_t* control = factory->create_plugin(factory, &kHost, id);
	check(control && control->init(control), "plugin init with the variable");
	check(udpOn(control) && !PortFree(port), "with the variable, UDP is on and holds the port");
	if (control) control->destroy(control);
	entry->deinit();
	printf("%d failure(s)\n", gFailures);
	return gFailures ? 1 : 0;
}

// Simulator mode, with its variables set by the caller: steps run while the host plays in
// real time, and the log records them.
int CheckSim(const char* pluginPath, const char* logPath)
{
	remove(logPath);
	const clap_plugin_entry_t* entry = LoadEntry(pluginPath);
	if (!entry || !entry->init(pluginPath)) return 1;
	auto* factory = (const clap_plugin_factory_t*)entry->get_factory(CLAP_PLUGIN_FACTORY_ID);
	const clap_plugin_t* plugin = factory->create_plugin(factory, &kHost, factory->get_plugin_descriptor(factory, 0)->id);
	check(plugin && plugin->init(plugin), "plugin init");
	CheckPorts(plugin);
	check(plugin->activate(plugin, kRate, 32, kBlock), "activate");
	Events ev;
	const auto block = std::chrono::microseconds((long long)(kBlock * 1e6 / kRate));
	auto next = std::chrono::steady_clock::now();
	for (int b = 0; b < (int)(4. * kRate / kBlock); ++b) { // 4 s, at the pace of a device
		Process(plugin, ev, -1., false);
		next += block;
		std::this_thread::sleep_until(next);
	}
	plugin->deactivate(plugin);
	plugin->destroy(plugin);
	entry->deinit();

	std::ifstream in(logPath);
	std::string line, log;
	int steps = 0, failed = 0, notes = 0, sums = 0;
	while (std::getline(in, line)) {
		log += line + "\n";
		if (line.find(" step ") != std::string::npos && line.find(": notes") != std::string::npos) ++notes;
		if (line.find(" step ") != std::string::npos && line.find(": sum") != std::string::npos) ++sums;
		if (line.find(" step ") != std::string::npos && line.find(" of 3, ") != std::string::npos) ++steps;
		if (line.find(" done ") != std::string::npos && line.find("failed") != std::string::npos) ++failed;
	}
	check(log.find(" #1 start script ") != std::string::npos, "the log starts with the script:\n" + log);
	check(log.find("step  preamble (1 paragraphs)") != std::string::npos, "the preamble runs");
	check(steps >= 4 && notes >= 1 && sums >= 1, "steps rotate, every 0.5 s: " + std::to_string(steps));
	check(log.find(", live: notes") != std::string::npos, "steps play live");
	check(log.find("out   5") != std::string::npos, "a step's output is logged");
	check(failed >= 1, "a failing step is logged as failed");
	check(log.find("audio blocks ") != std::string::npos && log.find(" #1 end") != std::string::npos,
	      "block timings and the end are logged");
	int on = 0;
	for (const Event& e : ev.list) on += e.data[0] == 0x90 && e.data[1] == 60;
	check(on >= 4, "the notes step plays: " + std::to_string(on) + " note-ons");
	if (gHits) check(gHits() == 0, "process() allocates, frees and locks nothing: " + std::to_string(gHits()) + " calls");
	printf("%d failure(s)\n", gFailures);
	return gFailures ? 1 : 0;
}

// The calling thread as a device's audio thread: on macOS, time-constrained to a block and in
// an audio workgroup, as Core Audio's IO thread; elsewhere unchanged. A default thread is
// preempted under load, and one outside a workgroup can run for seconds on a slow core.
class AudioThread {
public:
#ifdef __APPLE__
	AudioThread()
	{
		mach_timebase_info_data_t tb;
		mach_timebase_info(&tb);
		block_ = (uint64_t)(kBlock / kRate * 1e9 * tb.denom / tb.numer); // mach time units
		thread_time_constraint_policy_data_t p = {(uint32_t)block_, (uint32_t)(block_ / 2), (uint32_t)block_, 1};
		thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&p,
		                  THREAD_TIME_CONSTRAINT_POLICY_COUNT);
		group_ = AudioWorkIntervalCreate("test_clap_host", OS_CLOCK_MACH_ABSOLUTE_TIME, nullptr);
		joined_ = group_ && os_workgroup_join(group_, &token_) == 0;
		check(joined_, "the audio thread joins a workgroup");
	}
	~AudioThread()
	{
		if (joined_) os_workgroup_leave(group_, &token_);
		if (group_) os_release(group_);
	}
	// Around each block's work: its deadline is a block away.
	void begin()
	{
		const uint64_t now = mach_absolute_time();
		if (joined_) (void)os_workgroup_interval_start(group_, now, now + block_, nullptr);
	}
	void end()
	{
		if (joined_) (void)os_workgroup_interval_finish(group_, nullptr);
	}

private:
	uint64_t block_ = 0;
	os_workgroup_interval_t group_ = nullptr;
	os_workgroup_join_token_s token_;
	bool joined_ = false;
#else
	void begin() {}
	void end() {}
#endif
};

// Simulator mode with tests/hosts/sim-dirt.fk, for seconds at a device's pace: every step runs,
// none fails, and the output sounds; with budget, no block is over it (docs/dev/dirt-acceptance.md,
// step 5). Shared CI machines miss it, so ctest runs that under its own label.
int CheckSimDirt(const char* pluginPath, const char* logPath, double seconds, bool budget)
{
	remove(logPath);
	const clap_plugin_entry_t* entry = LoadEntry(pluginPath);
	if (!entry || !entry->init(pluginPath)) return 1;
	auto* factory = (const clap_plugin_factory_t*)entry->get_factory(CLAP_PLUGIN_FACTORY_ID);
	const clap_plugin_t* plugin = factory->create_plugin(factory, &kHost, factory->get_plugin_descriptor(factory, 0)->id);
	check(plugin && plugin->init(plugin), "plugin init");
	CheckPorts(plugin);
	check(plugin->activate(plugin, kRate, 32, kBlock), "activate");
	Events ev;
	const auto block = std::chrono::microseconds((long long)(kBlock * 1e6 / kRate));
	AudioThread thread;
	auto next = std::chrono::steady_clock::now();
	for (int b = 0; b < (int)(seconds * kRate / kBlock); ++b) {
		thread.begin();
		Process(plugin, ev, -1., false);
		thread.end();
		next += block;
		std::this_thread::sleep_until(next);
	}
	plugin->deactivate(plugin);
	plugin->destroy(plugin);
	entry->deinit();

	std::ifstream in(logPath);
	std::string line, log;
	int steps = 0, failed = 0, over = 0, reports = 0;
	double longest = 0., blockUs = 0.;
	while (std::getline(in, line)) {
		log += line + "\n";
		if (line.find(" step ") != std::string::npos && line.find(" of 5, ") != std::string::npos) ++steps;
		if (line.find(" done ") != std::string::npos && line.find("failed") != std::string::npos) ++failed;
		const size_t at = line.find(", over budget ");
		if (at == std::string::npos) continue;
		++reports;
		over += atoi(line.c_str() + at + 14);
		double us = 0., of = 0.;
		const size_t l = line.find(", longest ");
		if (l != std::string::npos && sscanf(line.c_str() + l + 10, "%lf us of %lf us", &us, &of) == 2)
			longest = std::max(longest, us), blockUs = of;
	}
	float peak = 0.f;
	for (float x : ev.audio) peak = std::max(peak, std::fabs(x));
	check(log.find("step  preamble (2 paragraphs)") != std::string::npos, "the preamble runs:\n" + log);
	check(log.find("is not playing") == std::string::npos, "dirt and pat play");
	check(steps >= 5, "every step runs: " + std::to_string(steps));
	check(failed == 0, "no step fails: " + std::to_string(failed));
	check(peak > 0.01f, "the output sounds: peak " + std::to_string(peak));
	if (budget) check(reports >= 5 && over == 0, "no block over budget: " + std::to_string(over) + " in " + std::to_string(reports) + " reports");
	printf("longest block %.0f us of %.0f us\n", longest, blockUs);
	if (gHits) check(gHits() == 0, "process() allocates, frees and locks nothing: " + std::to_string(gHits()) + " calls");
	printf("%d failure(s)\n", gFailures);
	return gFailures ? 1 : 0;
}

int main(int argc, char** argv)
{
	if (argc == 4 && !strcmp(argv[2], "--sim")) return CheckSim(argv[1], argv[3]);
	if (argc == 5 && !strcmp(argv[2], "--state-udp")) return CheckStateUdp(argv[1], atoi(argv[3]), argv[4]);
	if (argc == 6 && !strcmp(argv[2], "--sim-dirt")) return CheckSimDirt(argv[1], argv[3], atof(argv[4]), !strcmp(argv[5], "budget"));
	if (argc < 4) {
		fprintf(stderr, "usage: test_clap_host <plugin> <cases file> <udp port>\n");
		return 2;
	}
	auto cases = ReadCases(argv[2]);
	for (const char* name : {"expr", "expr_out", "error", "note", "voices", "forever", "live_voice"}) {
		if (!cases.count(name)) {
			fprintf(stderr, "%s: no [%s] case\n", argv[2], name);
			return 2;
		}
	}
	gPort = atoi(argv[3]);
#ifdef _WIN32
	WSADATA wsa;
	WSAStartup(MAKEWORD(2, 2), &wsa);
#endif

	const clap_plugin_entry_t* entry = LoadEntry(argv[1]);
	check(entry != nullptr, "clap_entry exported");
	if (!entry) return 1;
	check(entry->init(argv[1]), "entry init");
	auto* factory = (const clap_plugin_factory_t*)entry->get_factory(CLAP_PLUGIN_FACTORY_ID);
	check(factory && factory->get_plugin_count(factory) == 1, "factory has one plugin");
	CheckDescriptor(factory);
	const char* id = factory->get_plugin_descriptor(factory, 0)->id;

	const clap_plugin_t* plugin = factory->create_plugin(factory, &kHost, id);
	check(plugin != nullptr, "create plugin");
	check(plugin->init(plugin), "plugin init");
	CheckPorts(plugin);
	check(plugin->activate(plugin, kRate, 32, 4096), "activate");
	check(plugin->start_processing(plugin), "start processing");

	CheckEval(cases);
	CheckAudio(plugin, cases);
	CheckClip(plugin, cases);
	CheckParams(plugin, cases);
	CheckControlsIn(plugin, cases);
	CheckStop(plugin, cases);
	std::string saved;
	CheckState(plugin, cases, saved);
	CheckLive(plugin, cases);
	CheckInstances(factory, id, plugin);

	plugin->stop_processing(plugin);
	plugin->deactivate(plugin);
	plugin->destroy(plugin);

	// A new instance restores the saved clip without evaluating anything.
	const clap_plugin_t* again = factory->create_plugin(factory, &kHost, id);
	check(again != nullptr && again->init(again), "new instance after destroy");
	if (again) {
		again->activate(again, kRate, 32, 4096);
		check(LoadState(again, saved), "new instance loads the saved state");
		Events ev = Play(again, 0., (int)(kBeatFrames / kBlock) + 1);
		check(ev.list.size() == 2 && Is(ev.list[0], 0, 0x90, 60) && Is(ev.list[1], kBeatFrames, 0x80, 60),
		      "the saved clip plays in a new instance:" + Describe(ev));
		again->deactivate(again);
		again->destroy(again);
	}

	entry->deinit();
	if (gHits) check(gHits() == 0, "process() allocates, frees and locks nothing: " + std::to_string(gHits()) + " calls");
	printf("%d failure(s)\n", gFailures);
	return gFailures ? 1 : 0;
}
