// funk-live as a CLAP plugin: funk's patterns (funk's docs/dev/patterns.md) behind
// projects/clap/plugin.cpp.
//
// `pat = <a Pattern Int>` loops in Live mode; an expression of type Pattern Int plays once,
// for one cycle, and the evaluation returns once its notes are queued. As a clip, either
// renders one cycle, which the clip repeats. A cycle is 2000 script ms: 4 beats, a bar of
// 4/4. Values are note + 128 * velocity + 16384 * (channel - 1), as funk's lib/midi.fk
// makes them; velocity 0 plays as 100.
//
// `d1 $ ...` and the other slots of lib/stream.fk play beside pat: they loop in Live mode, and
// as a clip a change to them renders one cycle of them all (funk's docs/dev/stream.md).
//
// `sig = <a g.Sig>` plays on the plugin's stereo output from the next block, as in
// funk-live --audio; `voices f` is d.poly of kVoices voices, which every note the plugin
// sends plays too (funk_voices, on the audio thread). The kernels are lib/kernels.fk,
// compiled into funkdsp.so, which the build puts in the bundle's Resources (beside the
// .clap on Linux). graph.fk's imports use glue.c, linked in (funk_glue), so no C compiler runs.
//
// A paragraph with a `foreign export` is kernels: $CC compiles it, off funk's thread, and the
// player looks in the newest library first, so a kernel of an old name replaces the old one.
// Libraries stay loaded until the plugin goes: a graph swap may still run the old code.
//
// Each instance has its own funk session (libfunk.h), on funk's own thread, with its own
// player and voices. Every funk call is queued to that thread from the instance's evaluator
// thread, which sends the MIDI, or from the host's main thread at activation.

#include "language.hpp"
#ifdef FUNK_HIGHLIGHT
#include "highlight.hpp"
#endif

#include "funk_lib.h" // kFunkLib: funk's lib modules, as {file name, source}

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <future>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

#include <cerrno>
#include <dlfcn.h>
#include <libgen.h>
#include <sys/stat.h>
#include <unistd.h>

extern "C" {
#include "controls.h"
#include "graph.h"
#include "libfunk.h"
#include "midi_clock.h"
#include "stream.h"
extern const funk_glue_entry funk_glue_table[]; // glue.c, from glue.fk by funk emit-c --glue
extern const int funk_glue_count;
}

namespace {

const double kCycleMs = 2000.;
const double kWindowMs = 10.;
const uint32_t kControlParams = 16; // "p1" to "p16", for controls' p.params
const int kCap = 4096; // events per window, as in kStep
const size_t kHeapLimit = (size_t)512 << 20, kThreshold = (size_t)16 << 20, kStackSize = (size_t)256 << 20;
// Each instance has a heap: kThreshold, not the default 128 MiB, cut a session's resident set
// from 119 to 43 MiB at the same speed (docs/dev/realtime.md, "Pacer").
const char* const kStep = "step buf ctl nctl a b = p.writeEventsWith (plusPtr nullPtr buf) 4096 pat (p.readControls (plusPtr nullPtr ctl) nctl) 2000000 a b";
const char* const kStepOnce = "stepOnce buf ctl nctl a b = p.writeEventsWith (plusPtr nullPtr buf) 4096 clipPat (p.readControls (plusPtr nullPtr ctl) nctl) 2000000 a b";
// for a control pattern: three Ints a MIDI message, its time, bytes and note length (control.fk)
const char* const kStepControls = "step buf ctl nctl a b = writeControlsWith (plusPtr nullPtr buf) 4096 pat (p.readControls (plusPtr nullPtr ctl) nctl) 2000000 1000000 a b";
const char* const kStepOnceControls = "stepOnce buf ctl nctl a b = writeControlsWith (plusPtr nullPtr buf) 4096 clipPat (p.readControls (plusPtr nullPtr ctl) nctl) 2000000 1000000 a b";
// ... with audio: each event through d.prepare dirt, so a sound of `dirt` plays as an event of
// its templates (docs/dev/dirt-sound.md); compiled again after dirt changes, so they name the new dirt
const char* const kStepDirt = "step buf ctl nctl a b = writeControlsWithBy (d.prepare dirt) (plusPtr nullPtr buf) 4096 pat (p.readControls (plusPtr nullPtr ctl) nctl) 2000000 1000000 a b";
const char* const kStepOnceDirt = "stepOnce buf ctl nctl a b = writeControlsWithBy (d.prepare dirt) (plusPtr nullPtr buf) 4096 clipPat (p.readControls (plusPtr nullPtr ctl) nctl) 2000000 1000000 a b";
// The slots, d1 and the rest (lib/stream.fk), each window: as kStepControls or kStepDirt, of
// playStack's onsets with their controls resolved (setF)
const char* const kSlots = "slots buf ctl nctl a b = case p.readControls (plusPtr nullPtr ctl) nctl of\n cl -> case resolveWindow cl (p.windowOnsets cl (playStack ()) 2000000 a b) of\n  es -> writeControlEvents (plusPtr nullPtr buf) 4096 es 2000000 1000000";
const char* const kSlotsDirt = "slots buf ctl nctl a b = case p.readControls (plusPtr nullPtr ctl) nctl of\n cl -> case resolveWindow cl (p.windowOnsets cl (playStack ()) 2000000 a b) of\n  es -> writeControlEventsBy (d.prepare dirt) (plusPtr nullPtr buf) 4096 es 2000000 1000000";
// after a window fails: each slot plays its previous pattern, as Tidal's
const char* const kRevertSlots = "revertSlots :: Int ->> Int\nrevertSlots x = do\n  setPreviousPatternOrSilence ()\n  x";
// dirt's templates, from a pool of this many stages
const char* const kPlayDirt = "playdirt :: Int ->> Int\nplaydirt u = do { d.playDirt audioPlayer 256 dirt ; 0 }";
// control.fk, every name unqualified, as Tidal's are
const char* const kControlImport = "import control (..)";
const char* const kStreamImport = "import stream (..)";

const int kVoices = 8;
const uint32_t kChannels = 2;

const char* const kDefaultCode =
	"-- Ctrl+Return (Cmd+Return on macOS) evaluates the paragraph around the caret, Ctrl+. stops.\n"
	"-- To hear it, evaluate `sig` first, the instrument, then a pattern, its notes.\n"
	"-- With Live on, `pat` loops; an expression of type Pattern Int plays once.\n"
	"-- `d1 $ note \"0 7\"` plays in a slot, as Tidal's; `hush ()` silences the slots.\n"
	"-- A cycle is one bar. Values: note + 128 * velocity + 16384 * (channel - 1).\n"
	"-- `sig` plays on the plugin's output; `voices f` plays each note it sends.\n"
	"\n"
	"sig = voices (\\gate freq -> d.adsr 0.01 0.2 0.5 0.3 gate\n"
	"                            * d.saw freq * 0.2)\n"
	"\n"
	"pat = p.stack [p.fastcat [p.atom 48, p.silence, p.atom 55, p.silence],\n"
	"               m.vel 70 (p.euclid 3 8 72)]\n"
	"\n"
	"p.fastcat [p.atom 60, p.atom 64, p.atom 67, p.atom 72]\n";

// kFunkLib's directory, named by a hash of its files and kept across loads: graph.fk's
// glue is cached by its compiler arguments, which name this directory, so a fresh
// directory per load compiled the glue again on every load. "" if it cannot be made. Its
// files are written once per process: instances would race on one temporary name.
std::string LibDir()
{
	static std::once_flag once;
	static std::string dir;
	std::call_once(once, [] {
		uint64_t h = 14695981039346656037u; // FNV-1a
		for (const auto& m : kFunkLib)
			for (const char* p : {m.name, "", m.source, ""})
				for (const char* c = p;; c++) {
					h = (h ^ (unsigned char)*c) * 1099511628211u;
					if (!*c) break;
				}
		const char *x = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
		const std::string base = x && *x ? x : std::string(home && *home ? home : "/tmp") + "/.cache";
		char name[32];
		snprintf(name, sizeof name, "%016llx", (unsigned long long)h);
		const std::string d = base + "/funk/plugin/" + name;
		for (const std::string& part : {base, base + "/funk", base + "/funk/plugin", d})
			if (mkdir(part.c_str(), 0755) != 0 && errno != EEXIST) return;
		for (const auto& m : kFunkLib) {
			const std::string path = d + "/" + m.name;
			if (access(path.c_str(), F_OK) == 0) continue; // same content: the directory is named by it
			const std::string tmp = path + "." + std::to_string(getpid());
			FILE* f = fopen(tmp.c_str(), "w");
			if (!f) return;
			const bool written = fputs(m.source, f) >= 0;
			if (fclose(f) != 0 || !written || rename(tmp.c_str(), path.c_str()) != 0) {
				unlink(tmp.c_str());
				return;
			}
		}
		dir = d;
	});
	return dir;
}

// What lib/stream.fk's host functions read and set: one per instance, reached from funk's
// thread, the only one that calls them (stream.h), through tSlotHost.
struct SlotHost {
	double nextMs = 0.;              // script ms of the next window, set before each funk call
	funk_controls* controls = nullptr; // the instance's
	bool tempoAsked = false;         // setcps, setCycle and the like were called: the DAW's tempo stays
};
thread_local SlotHost* tSlotHost = nullptr;

class Session {
public:
	Session()
	{
		dir_ = LibDir();
		if (dir_.empty()) return;
		Start start{this, {}};
		std::future<bool> ok = start.started.get_future();
		thread_ = std::thread([this, &start] {
			// A runaway pattern meets a limit, as a runtime error, before it takes the host's memory.
			// graph.h, for glue compiled if the linked glue does not match.
			cc_args_[0] = "-I";
			cc_args_[1] = dir_.c_str();
			const funk_config config{kHeapLimit, kThreshold, kStackSize, cc_args_, 2};
			funk_ = funk_new(&config);
			if (!funk_) {
				start.started.set_value(false);
				return;
			}
			funk_run(funk_, &Session::Main, &start);
			funk_free(funk_);
		});
		ok_ = ok.get();
	}

	~Session()
	{
		{
			std::lock_guard<std::mutex> lock(mutex_);
			quit_ = true;
		}
		cv_.notify_one();
		if (thread_.joinable()) thread_.join();
	}

	bool ok() const { return ok_; }
	funk* handle() const { return funk_; }
	bool graphs() const { return graphs_; } // graph.fk's imports compiled: audio is possible
	void setSlotHost(SlotHost* host) { slotHost_ = host; } // before any call

	// Runs fn on funk's thread, with what funk writes meanwhile appended to out. A Stop
	// (midi_clock_cancelled, on the evaluator thread) interrupts it; returns whether one did.
	// Other threads pass stoppable false: the clock belongs to the evaluator thread.
	bool call(const std::function<void()>& fn, std::string* out, bool stoppable = true)
	{
		std::packaged_task<void()> task([this, &fn, out] {
			tSlotHost = slotHost_;
			out_ = out;
			fn();
			out_ = nullptr;
		});
		std::future<void> done = task.get_future();
		{
			std::lock_guard<std::mutex> lock(mutex_);
			jobs_.push_back(std::move(task));
		}
		cv_.notify_one();
		bool interrupted = false;
		while (done.wait_for(std::chrono::milliseconds(5)) != std::future_status::ready) {
			if (stoppable && midi_clock_cancelled()) {
				funk_interrupt(funk_); // again on each poll: a call that starts afterwards clears it
				interrupted = true;
			}
		}
		return interrupted;
	}

	// On funk's thread: evaluates src, its value appended to out.
	bool eval(const std::string& src, std::string& out)
	{
		char* shown = nullptr;
		const bool ok = funk_eval(funk_, src.c_str(), "<eval>", &shown);
		if (shown) out += std::string(shown) + "\n";
		free(shown);
		return ok;
	}

private:
	struct Start {
		Session* session;
		std::promise<bool> started;
	};

	static int Main(funk* f, void* arg)
	{
		auto* start = static_cast<Start*>(arg);
		Session& s = *start->session;
		std::promise<bool>* started = &start->started;
		char* shown = nullptr;
		// graph.fk's imports: the plugin's own functions, which it does not export
#define PROVIDE(fn) funk_provide(f, #fn, (void*)fn);
		PROVIDE(funk_graph_new) PROVIDE(funk_graph_add) PROVIDE(funk_graph_control) PROVIDE(funk_graph_name) PROVIDE(funk_graph_ugen)
		PROVIDE(funk_graph_output) PROVIDE(funk_graph_outputs) PROVIDE(funk_graph_memory) PROVIDE(funk_graph_table_file) PROVIDE(funk_graph_table_values) PROVIDE(funk_graph_table_builtin) PROVIDE(funk_table_error) PROVIDE(funk_sample_path) PROVIDE(funk_player_new) PROVIDE(funk_player_send) PROVIDE(funk_player_frames)
		PROVIDE(funk_player_play) PROVIDE(funk_player_render_channels) PROVIDE(funk_player_render_wav) PROVIDE(funk_player_free)
		PROVIDE(funk_graph_bus) PROVIDE(funk_graph_in) PROVIDE(funk_templates_new) PROVIDE(funk_templates_add)
		PROVIDE(funk_templates_free) PROVIDE(funk_player_templates) PROVIDE(funk_player_seed) PROVIDE(funk_player_event_begin)
		PROVIDE(funk_player_event_param) PROVIDE(funk_player_event_end) PROVIDE(funk_player_event_counts)
		// stream.fk's (stream.h): the slots, in funkgraph's stream.c; the clock and controls, below
		PROVIDE(funk_stream_replace) PROVIDE(funk_stream_get) PROVIDE(funk_stream_count) PROVIDE(funk_stream_key)
		PROVIDE(funk_stream_at) PROVIDE(funk_stream_first) PROVIDE(funk_stream_firsts) PROVIDE(funk_stream_first_at)
		PROVIDE(funk_stream_expired) PROVIDE(funk_stream_set_global) PROVIDE(funk_stream_global) PROVIDE(funk_stream_now)
		PROVIDE(funk_stream_random) PROVIDE(funk_stream_cps) PROVIDE(funk_stream_set_cps) PROVIDE(funk_stream_cycle_now)
		PROVIDE(funk_stream_set_cycle) PROVIDE(funk_stream_nudge) PROVIDE(funk_stream_set_nudge) PROVIDE(funk_stream_set_state)
		PROVIDE(funk_stream_control) PROVIDE(funk_stream_controls) PROVIDE(funk_stream_ncontrols)
#undef PROVIDE
		funk_glue(f, funk_glue_table, funk_glue_count); // graph.fk's imports: no C compiler needed
		funk_module_dir(f, s.dir_.c_str());
		funk_output(f, &Session::Output, &s);
		bool ok = funk_eval(f, "import pattern as p", "<setup>", &shown) && funk_eval(f, "import pattern (..)", "<setup>", &shown)
		          && funk_eval(f, "import midi as m", "<setup>", &shown)
		          && funk_eval(f, kControlImport, "<setup>", &shown) && funk_eval(f, kStreamImport, "<setup>", &shown)
		          && funk_eval(f, kRevertSlots, "<setup>", &shown);
		// If the linked glue does not match and no C compiler runs, graph.fk's imports fail:
		// MIDI still plays, the output is silent.
		s.graphs_ = ok && funk_eval(f, "import graph as g", "<setup>", &shown) && funk_eval(f, "import dsp as d", "<setup>", &shown)
		            && funk_eval(f, "dirt = d.noDirt", "<setup>", &shown);
		if (ok && !s.graphs_) fputs("funk-live: no audio: graph.fk's foreign imports did not compile\n", stderr);
		ok = ok && funk_eval(f, s.graphs_ ? kSlotsDirt : kSlots, "<setup>", &shown);
		started->set_value(ok);
		if (!ok) return 1;
		for (;;) {
			std::packaged_task<void()> task;
			{
				std::unique_lock<std::mutex> lock(s.mutex_);
				s.cv_.wait(lock, [&s] { return s.quit_ || !s.jobs_.empty(); });
				if (s.jobs_.empty()) {
					funk_stream_reset(); // this thread's, which ends with the session
					return 0;
				}
				task = std::move(s.jobs_.front());
				s.jobs_.pop_front();
			}
			task();
		}
	}

	static void Output(void* ctx, int stream, const char* text, size_t n)
	{
		(void)stream;
		auto* s = static_cast<Session*>(ctx);
		if (s->out_) s->out_->append(text, n);
		else fwrite(text, 1, n, stderr);
	}

	std::string dir_;
	const char* cc_args_[2] = {};
	funk* funk_ = nullptr;
	bool ok_ = false, graphs_ = false;
	std::string* out_ = nullptr; // funk's thread only
	SlotHost* slotHost_ = nullptr;
	std::mutex mutex_;
	std::condition_variable cv_;
	std::deque<std::packaged_task<void()>> jobs_;
	bool quit_ = false;
	std::thread thread_;
};

// A paragraph of kernels: a line starts with `foreign export`.
bool IsKernels(const std::string& code)
{
	const char* const word = "foreign export";
	for (size_t at = 0; at < code.size(); at = code.find('\n', at) + 1) {
		if (code.compare(at, strlen(word), word) == 0) return true;
		if (code.find('\n', at) == std::string::npos) break;
	}
	return false;
}

struct KernelBuild {
	std::string code, dir, library, messages;
	void* handle = nullptr; // library, opened
	static void Output(void* ctx, int, const char* text, size_t n) { static_cast<KernelBuild*>(ctx)->messages.append(text, n); }
	static int Run(funk* f, void* arg)
	{
		auto* b = static_cast<KernelBuild*>(arg);
		funk_output(f, &KernelBuild::Output, b);
		funk_module_dir(f, b->dir.c_str());
		// Named by its content: the generated C holds this path, and an unchanged kernel must hit
		// the cache, keep its address and so keep its nodes' states. Builds is why one at a time.
		static std::mutex builds;
		std::lock_guard<std::mutex> lock(builds);
		uint64_t h = 14695981039346656037u; // FNV-1a
		for (const char c : b->code) h = (h ^ (unsigned char)c) * 1099511628211u;
		const std::string path = b->dir + "/kernel." + std::to_string(getpid()) + "." + std::to_string(h) + ".fk";
		FILE* file = fopen(path.c_str(), "w");
		if (!file || fputs(b->code.c_str(), file) < 0) {
			b->messages += "funk-live: cannot write " + path + "\n";
			if (file) fclose(file);
			return 1;
		}
		fclose(file);
		char* so = funk_compile_kernels(f, path.c_str());
		if (so) b->library = so;
		free(so);
		unlink(path.c_str());
		// messages name the temporary file; a reader knows the paragraph
		for (size_t at; (at = b->messages.find(path)) != std::string::npos;) b->messages.replace(at, path.size(), "<kernel>");
		return 0;
	}
};

// On its own thread: a session of its own, since exports cannot be installed in one that
// evaluates, and funk's thread stays free to query a looping pat.
void BuildKernels(KernelBuild* b)
{
	const funk_config config{kHeapLimit, kThreshold, kStackSize, nullptr, 0};
	funk* f = funk_new(&config);
	if (!f) {
		b->messages += "funk-live: cannot start a session for the kernels\n";
		return;
	}
	funk_run(f, &KernelBuild::Run, b);
	funk_free(f);
	// Here, not on funk's thread: macOS checks a new library at its first dlopen, for about
	// 250 ms, which would stall a looping pat.
	if (b->library.empty()) return;
	b->handle = dlopen(b->library.c_str(), RTLD_NOW | RTLD_LOCAL);
	if (!b->handle) b->messages += std::string("funk-live: cannot load the kernels: ") + dlerror() + "\n";
}

// --- audio ------------------------------------------------------------------

// funkdsp.so: in the bundle's Resources on macOS, beside the .clap elsewhere.
std::string KernelsPath()
{
	Dl_info info;
	if (!dladdr((void*)&kLanguage, &info) || !info.dli_fname) return "funkdsp.so";
	std::string path = info.dli_fname;
	std::string dir = dirname(&path[0]);
#ifdef __APPLE__
	return dir + "/../Resources/funkdsp.so";
#else
	return dir + "/funkdsp.so";
#endif
}

// A type such as `Num a => pattern.Pattern a`. Checked before `:: p.Pattern Int` is tried, since
// by Num (Pattern a) a bare number would pass as a pattern.
bool IsPatternType(const char* type)
{
	if (!type) return false;
	std::string t = type;
	const size_t arrow = t.rfind("=> ");
	if (arrow != std::string::npos) t = t.substr(arrow + 3);
	t = t.substr(0, t.find(' '));
	return t.substr(t.rfind('.') + 1) == "Pattern";
}

// A pattern of control.fk's Controls: "pattern.Pattern control.Controls".
bool IsControlsType(const char* type)
{
	return IsPatternType(type) && std::string(type).find("Controls") != std::string::npos;
}

// code as the body of `clipPat`, indented, so that its lines continue the definition
std::string AsOnce(const std::string& code)
{
	std::string s = "clipPat = (\n  ";
	for (char c : code) {
		s += c;
		if (c == '\n') s += "  ";
	}
	return s + "\n  ) :: p.Pattern Int";
}

std::string AsOnceControls(const std::string& code)
{
	const std::string s = AsOnce(code);
	return s.substr(0, s.size() - 3) + "Controls";
}

// The slots' StablePtrs: each replace, mute or `once` gives a new one, so a change shows here.
std::vector<void*> SlotSignature()
{
	std::vector<void*> sig;
	for (long i = 0; i < funk_stream_count(); i++) sig.push_back(funk_stream_at(i));
	sig.push_back(nullptr);
	for (long i = 0; i < funk_stream_firsts(); i++) sig.push_back(funk_stream_first_at(i));
	return sig;
}

class FunkLanguage : public Language {
public:
	FunkLanguage()
	{
		slotHost_.controls = &controls_;
		session_.setSlotHost(&slotHost_);
	}

	~FunkLanguage() override
	{
		for (int i = 0; i < nOsc_; i++) funk_osc_close(oscFds_[i]);
		funk_voices_free(audio_.voices);
		funk_player_free(audio_.player); // the host deactivated: the audio thread is done with it
		if (audio_.kernels) dlclose(audio_.kernels);
		for (void* lib : audio_.compiled) dlclose(lib);
	}

	bool ok() const { return session_.ok(); }

	void setLive(bool live) override { live_ = live; }

	void eval(const std::string& code, std::string& out) override
	{
		Session& s = session_;
		if (IsKernels(code)) {
			loadKernels(code, out);
			return;
		}
		// An expression of type Pattern Int becomes `once`; anything else fails here quietly.
		std::string ignored;
		bool once = false;
		if (s.call([&] {
			    char* type = funk_type_of(s.handle(), code.c_str(), "<eval>");
			    onceControls_ = IsControlsType(type);
			    once = IsPatternType(type) && (onceControls_ ? s.eval(AsOnceControls(code), ignored) && s.eval(stepOnceControls(), ignored)
			                                                 : s.eval(AsOnce(code), ignored) && s.eval(kStepOnce, ignored));
			    free(type);
		    }, &ignored)) {
			out += "stopped\n"; // a pattern whose evaluation does not end
			return;
		}
		bool pat = false, slotsChanged = false;
		if (!once) {
			slotHost_.nextMs = looping_ ? grid_ : midi_clock_ms();
			const bool interrupted = s.call([&] {
				const std::vector<void*> before = SlotSignature();
				const bool evaluated = s.eval(code, out);
				slotsChanged = SlotSignature() != before;
				haveSlots_ = funk_stream_count() > 0 || funk_stream_firsts() > 0;
				if (slotHost_.tempoAsked) out += "funk-live: the DAW sets the tempo and the cycle; the plugin keeps them\n";
				slotHost_.tempoAsked = false;
				if (!evaluated) return;
				// Read before any of them evaluates, which forgets what code defined.
				funk* h = s.handle();
				const bool defSig = funk_defined(h, "sig"), defDirt = funk_defined(h, "dirt");
				const bool defControls = funk_defined(h, "controls"), defPat = funk_defined(h, "pat");
				if (defSig) playSig(out);
				if (defDirt) playDirt(out);
				if (defControls) bindControls(out);
				if (!defPat) return;
				// Compiled again, so that it names the new pat; as a clip, pat plays once.
				char* type = funk_type_of(s.handle(), "pat", "<eval>");
				const bool controls = IsControlsType(type);
				free(type);
				pat = s.eval(controls ? stepControls() : kStep, out)
				      && (live_ || (s.eval("clipPat = pat", out) && s.eval(controls ? stepOnceControls() : kStepOnce, out)));
				if (pat) stepControls_ = onceControls_ = controls;
				else out += "funk-live: pat is not playing: it must be a Pattern Int or of Controls\n";
			}, &out);
			if (interrupted) out += "stopped\n";
		}
		// Compiling may outlast the lookahead: the notes start where they still play on time.
		midi_clock_catch_up();
		const double start = midi_clock_ms();
		// The slots loop in Live mode; as a clip, a change to them renders one cycle of them all.
		const bool slotsClip = !live_ && slotsChanged && haveSlots_;
		if (live_ && (pat || haveSlots_)) {
			if (!looping_) grid_ = start;
			looping_ = true;
			if (pat) {
				patLoops_ = true;
				patternCycle_ = grid_ / kCycleMs;
			}
		}
		if (once || (pat && !live_) || slotsClip) {
			// Its cycle is queued now. While pat loops, messages before grid_ are sent: it starts there at the earliest.
			const double from = looping_ ? std::max(start, grid_) : start;
			double last = from;
			for (double a = 0.; a < kCycleMs && !midi_clock_cancelled(); a += kWindowMs) {
				if ((once || pat) && !query("stepOnce", a, a + kWindowMs, from, &last, out)) break;
				if (slotsClip && !query("slots", a, a + kWindowMs, from, &last, out)) break;
				// Live, what is due and known is sent between windows: all of them can outlast the lookahead.
				if (!live_) continue;
				midi_clock_catch_up();
				const double known = from + a + kWindowMs;
				double t;
				if (nextWake(&t) && t <= midi_clock_ms() && (looping_ ? t + kWindowMs <= known : t < known)) resume(t, out);
			}
			// The clock restarts at each clip, so `once` patterns would never expire.
			if (slotsClip) s.call([] { funk_stream_expire_firsts(); }, &out, false);
			// Live, the evaluation returns once these are sent, as other languages' do.
			double t;
			while (live_ && !midi_clock_cancelled() && !pending_.empty() && pending_.top().ms <= last && nextWake(&t)) {
				midi_clock_wait_until(t);
				if (midi_clock_cancelled()) break;
				resume(t, out);
			}
		}
	}

	// While pat loops, its next window; else the next message.
	bool nextWake(double* ms) override
	{
		if (looping_) *ms = grid_;
		else if (!pending_.empty()) *ms = pending_.top().ms;
		else return false;
		return true;
	}

	void resume(double ms, std::string& out) override
	{
		if (looping_ && grid_ <= ms) {
			if (patLoops_ && !query("step", grid_, grid_ + kWindowMs, 0., nullptr, out)) patLoops_ = false;
			if (haveSlots_) query("slots", grid_, grid_ + kWindowMs, 0., nullptr, out);
			looping_ = patLoops_ || haveSlots_;
			grid_ += kWindowMs;
		}
		// In time order: while pat loops, only what precedes its next window.
		while (!pending_.empty() && (looping_ ? pending_.top().ms < grid_ : pending_.top().ms <= ms)) {
			midi_clock_set_ms(pending_.top().ms);
			midi_out_send(nullptr, pending_.top().msg, pending_.top().size);
			pending_.pop();
		}
	}

	void stopVoices() override
	{
		looping_ = patLoops_ = false;
		pending_ = {};
	}

	void stopSound(std::string& out) override
	{
		if (haveSlots_) { // as Tidal's hush: each slot silent, until it is given a pattern again
			session_.call([&] { session_.eval("hush ()", out); }, &out, false);
			haveSlots_ = false;
		}
		if (!audio_.ready) return;
		// dirt's events and tails too: without sig they play as the orbits are
		if (audio_.player) funk_player_hush(audio_.player);
		if (!audio_.haveSig) return;
		audio_.haveSig = false;
		long arg = 0, r = 0;
		session_.call([&] {
			if (session_.eval("hushsig :: Int ->> Int\nhushsig u = do { g.play audioPlayer g.Silence ; 0 }", out))
				funk_call(session_.handle(), "hushsig", 1, &arg, &r);
		}, &out, false);
		out += "sig is silent until it is evaluated again\n";
	}

	// False only if funk did not start; without audio, MIDI still plays and the output is silent.
	bool audioActivate(double rate, uint32_t maxFrames) override
	{
		if (!session_.ok()) return false;
		if (!session_.graphs()) return true;
		if (!audio_.kernels) {
			const std::string path = KernelsPath();
			audio_.kernels = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
			if (!audio_.kernels) {
				fprintf(stderr, "funk-live: no audio: cannot load the kernels: %s\n", dlerror());
				return true;
			}
		}
		if (!audio_.player) {
			audio_.player = funk_player_new();
			audio_.voices = audio_.player ? funk_voices_new(audio_.player, kVoices, true) : nullptr;
			if (!audio_.voices) return false;
		}
		// A new rate needs graphs built for it: audioPlayer is defined again, and sig played.
		audio_.rate = rate;
		audio_.maxFrames = maxFrames;
		bool ok = false;
		std::string out;
		session_.call([&] {
			char voices[768];
			snprintf(voices, sizeof voices,
			         "voices :: (g.Sig -> g.Sig -> g.Sig) -> g.Sig\nvoices f = d.poly %d f\nvoicesIx :: (Int -> g.Sig -> g.Sig -> g.Sig) -> g.Sig\nvoicesIx f = d.polyIx %d f\n"
			         "voicesWith :: (g.Sig -> g.Sig -> (String -> Float -> g.Sig) -> g.Sig) -> g.Sig\nvoicesWith f = d.polyWith %d f\n"
			         "voicesOn :: Int -> (g.Sig -> g.Sig -> g.Sig) -> g.Sig\nvoicesOn ch f = d.polyOn ch %d f",
			         kVoices, kVoices, kVoices, kVoices);
			ok = session_.eval(playerSource(), out) && session_.eval(voices, out);
			audio_.ready = ok;
			if (ok && audio_.haveSig) playSig(out);
			if (ok && audio_.haveDirt) playDirt(out);
		}, &out, false);
		if (!out.empty()) fputs(out.c_str(), stderr);
		return ok;
	}

	// The audio thread: a note at its frame, on its channel's voices or the shared ones.
	void audioNote(uint32_t offset, const uint8_t* data) override
	{
		if (!audio_.voices) return;
		const int64_t frame = funk_player_frames(audio_.player) + offset;
		auto& q = params_;
		if (data[0] == kTagParam) {
			q.id = data[1], q.bits = data[2], q.part = 1;
		} else if (data[0] == kTagMore && q.part == 1) {
			q.bits |= (uint32_t)data[1] << 7 | (uint32_t)data[2] << 14, q.part = 2;
		} else if (data[0] == kTagMore && q.part == 2) {
			q.bits |= (uint32_t)data[1] << 21 | (uint32_t)data[2] << 28, q.part = 0;
			if (q.n < 32) {
				q.names[q.n] = paramNames_[q.id];
				memcpy(&q.values[q.n++], &q.bits, sizeof q.bits);
			}
		} else if (data[0] == kTagTrigger) {
			funk_voices_trigger(audio_.voices, frame, sampleKeys_[data[1] | data[2] << 7], q.n, q.names, q.values);
			q.n = 0;
		} else if ((data[0] & 0xF0) == 0x90 && data[2]) {
			funk_voices_on_with(audio_.voices, frame, INT64_MAX, data[0] & 15, data[1], data[2], q.n, q.names, q.values);
			q.n = 0;
		} else if ((data[0] & 0xF0) == 0x80 || (data[0] & 0xF0) == 0x90) {
			funk_voices_off(audio_.voices, frame, data[0] & 15, data[1]);
		}
	}

	void midiIn(const uint8_t* data) override
	{
		if ((data[0] & 0xF0) == 0xB0) ccIn_[data[0] & 15][data[1] & 127].store((int16_t)((data[2] & 127) + 1), std::memory_order_relaxed);
	}

	void param(uint32_t index, double value) override
	{
		if (index < kControlParams) paramIn_[index].store(value, std::memory_order_relaxed);
	}

	void audioRender(float* const* out, uint32_t channels, uint32_t frames) override
	{
		if (audio_.player) funk_player_render_channels(audio_.player, out, (int)channels, (int)frames);
		else Language::audioRender(out, channels, frames);
	}

private:
	// audioPlayer, with the newest kernels first: graph.fk takes the first of a name.
	std::string playerSource() const
	{
		std::string libs;
		for (auto it = audio_.compiled.rbegin(); it != audio_.compiled.rend(); ++it) libs += "plusPtr nullPtr " + std::to_string((long)*it) + ", ";
		char src[256];
		snprintf(src, sizeof src, "plusPtr nullPtr %ld] %.17g %u", (long)audio_.kernels, audio_.rate, audio_.maxFrames);
		return "audioPlayer = g.Player (plusPtr nullPtr " + std::to_string((long)audio_.player) + ") [" + libs + src;
	}

	// A failure leaves the old kernels and the old graph playing. $CC cannot be interrupted, so
	// a Stop waits for it; pat's windows go on meanwhile, up to the host's clock, never past it.
	void loadKernels(const std::string& code, std::string& out)
	{
		if (!session_.graphs()) {
			out += "funk-live: no audio, so no kernels\n";
			return;
		}
		const auto started = std::chrono::steady_clock::now();
		KernelBuild build;
		build.code = code;
		build.dir = LibDir();
		std::future<void> done = std::async(std::launch::async, BuildKernels, &build);
		while (done.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready) {
			if (midi_clock_cancelled()) continue;
			midi_clock_catch_up();
			double t;
			if (looping_ && nextWake(&t) && t <= midi_clock_ms()) resume(t, out);
		}
		out += build.messages;
		if (midi_clock_cancelled()) {
			if (build.handle) dlclose(build.handle);
			out += "stopped\n";
			return;
		}
		if (!build.handle) {
			if (build.messages.empty()) out += "funk-live: the kernels did not compile\n";
			return;
		}
		session_.call([&] {
			void* lib = build.handle;
			// dlopen of a path already loaded gives its handle: the kernels become the newest again
			const auto again = std::find(audio_.compiled.begin(), audio_.compiled.end(), lib);
			if (again != audio_.compiled.end()) {
				audio_.compiled.erase(again);
				dlclose(lib);
			}
			audio_.compiled.push_back(lib);
			if (audio_.ready && session_.eval(playerSource(), out)) {
				if (audio_.haveSig) playSig(out);
				if (audio_.haveDirt) playDirt(out);
			}
			const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
			out += "kernels loaded in " + std::to_string(ms) + " ms\n";
		}, &out, false);
	}

	// On funk's thread: compiled again after sig changes, so it names the new sig.
	void playSig(std::string& out)
	{
		audio_.haveSig = true;
		if (!audio_.ready) return;
		long arg = 0, r = 0;
		if (!session_.eval("playsig :: Int ->> Int\nplaysig u = do { g.play audioPlayer sig ; 0 }", out) ||
		    !funk_call(session_.handle(), "playsig", 1, &arg, &r))
			out += "funk-live: sig is not playing: it must be a g.Sig of funkdsp.so's kernels\n";
	}

	// On funk's thread: dirt's templates, and the steps of control patterns compiled again, so
	// they name the new dirt. One that fails leaves the last set playing.
	void playDirt(std::string& out)
	{
		audio_.haveDirt = true;
		if (stepControls_) session_.eval(stepControls(), out);
		if (onceControls_ && !live_) session_.eval(stepOnceControls(), out);
		session_.eval(session_.graphs() ? kSlotsDirt : kSlots, out);
		if (!audio_.ready) return;
		long arg = 0, r = 0;
		if (!session_.eval(kPlayDirt, out) || !funk_call(session_.handle(), "playdirt", 1, &arg, &r))
			out += "funk-live: dirt is not playing: it must be a d.Dirt of funkdsp.so's kernels\n";
	}

	const char* stepControls() { return session_.graphs() ? kStepDirt : kStepControls; }
	const char* stepOnceControls() { return session_.graphs() ? kStepOnceDirt : kStepOnceControls; }

	struct Msg {
		double ms;
		uint64_t seq;
		unsigned char msg[3];
		unsigned char size = 3;
		// later first out of the heap; at one time, note-offs first, so a note that ends
		// where the next begins is released first
		bool operator>(const Msg& o) const
		{
			if (ms != o.ms) return ms > o.ms;
			const bool on = (msg[0] & 0xf0) == 0x90, oon = (o.msg[0] & 0xf0) == 0x90;
			if (on != oon) return on;
			return seq > o.seq;
		}
	};

	// Queues the notes of step (or stepOnce) for [a, b) of its own ms, at origin + time.
	// last, if given, gets the latest message time. False if the pattern failed, which out reports.
	bool query(const char* step, double a, double b, double origin, double* last, std::string& out)
	{
		// a clip plays from its own cycle 0; a loop from the cycle pat changed at
		for (int i = 0; i < nOsc_; i++) funk_osc_poll(oscFds_[i], &controls_);
		for (int c = 0; c < 16; c++)
			for (int k = 0; k < 128; k++) {
				const int16_t v = ccIn_[c][k].exchange(0, std::memory_order_relaxed);
				if (v && ccOn_) funk_control_cc(&controls_, c, k, v - 1);
			}
		if (paramsOn_)
			for (uint32_t i = 0; i < kControlParams; i++)
				funk_control_float(&controls_, ("p" + std::to_string(i + 1)).c_str(), paramIn_[i].load(std::memory_order_relaxed));
		funk_control_float(&controls_, "_cps", 1000. / kCycleMs);
		funk_control_float(&controls_, "_t_pattern", strcmp(step, "step") ? 0. : patternCycle_);
		long args[5] = {(long)buf_, (long)controls_.e, controls_.n, std::lround(a * 1000), std::lround(b * 1000)}, n = 0;
		bool ok = false;
		const bool slots = !strcmp(step, "slots");
		slotHost_.nextMs = looping_ ? grid_ : midi_clock_ms();
		session_.call([&] {
			ok = funk_call(session_.handle(), step, 5, args, &n);
			long r = 0;
			if (!ok && slots && !funk_call(session_.handle(), "revertSlots", 1, args, &r))
				out += "funk-live: the slots could not return to their previous patterns\n";
		}, &out);
		if (!ok && slots) {
			out += "funk-live: a window failed; each slot returns to its previous pattern\n";
			return true;
		}
		if (!ok) {
			out += "funk-live: the pattern failed; it stops until it is evaluated again\n";
			return false;
		}
		if (n > kCap) out += "funk-live: " + std::to_string(n) + " events in one window; played " + std::to_string(kCap) + "\n";
		// A clip's note-offs end 1 ms before its bar: at the bar they would grow the clip by one,
		// and within half a frame of it the clip player drops them as it loops.
		const double end = origin + kCycleMs - 1.;
		if (slots || (!strcmp(step, "step") ? stepControls_ : onceControls_)) {
			std::string name; // a name's chunks so far
			for (long i = 0; i < n && i < kCap; i++) {
				const double at = origin + buf_[3 * i] / 1000.;
				const long m = buf_[3 * i + 1], length = buf_[3 * i + 2];
				const unsigned char st = m & 255, d1 = (m >> 8) & 255, d2 = (m >> 16) & 255, size = (m >> 24) & 3;
				if (st == kRecordName) {
					for (int b = 0; b < 8 && ((unsigned long)length >> (8 * b) & 255); b++) name += (char)((unsigned long)length >> (8 * b) & 255);
					continue;
				}
				if (st == kRecordParam) { // its name's id, then 32 bits of float, 7 a byte
					double x;
					memcpy(&x, &length, sizeof x);
					const float v = (float)x;
					uint32_t bits;
					memcpy(&bits, &v, sizeof bits);
					const int id = internName(paramIds_, paramNames_[0], kParamNames, sizeof paramNames_[0], name);
					name.clear();
					if (id < 0) continue;
					pending_.push({at, seq_++, {kTagParam, (unsigned char)id, (unsigned char)(bits & 127)}});
					pending_.push({at, seq_++, {kTagMore, (unsigned char)(bits >> 7 & 127), (unsigned char)(bits >> 14 & 127)}});
					pending_.push({at, seq_++, {kTagMore, (unsigned char)(bits >> 21 & 127), (unsigned char)(bits >> 28)}});
					continue;
				}
				if (st == kRecordTrigger) {
					const int id = internName(sampleIds_, sampleKeys_[0], kSampleKeys, sizeof sampleKeys_[0], "s." + name);
					name.clear();
					if (id >= 0) pending_.push({at, seq_++, {kTagTrigger, (unsigned char)(id & 127), (unsigned char)(id >> 7)}});
					continue;
				}
				double latest = at;
				if ((st & 0xF0) == 0x90 && length >= 0) {
					double off = at + std::max(length / 1000., 0.001);
					if (!live_) off = std::min(off, end);
					pending_.push({off, seq_++, {(unsigned char)(0x80 | (st & 15)), d1, 0}});
					latest = off;
				}
				pending_.push({at, seq_++, {st, d1, d2}, size});
				if (last) *last = std::max(*last, latest);
			}
			return true;
		}
		for (long i = 0; i < n && i < kCap; i++) {
			const double at = origin + buf_[3 * i] / 1000.;
			double off = at + std::max(buf_[3 * i + 1] / 1000., 0.001);
			if (!live_) off = std::min(off, end);
			const long v = buf_[3 * i + 2];
			const unsigned char key = v & 127, vel = (v >> 7) & 127, ch = (v >> 14) & 15;
			pending_.push({at, seq_++, {(unsigned char)(0x90 | ch), key, vel ? vel : (unsigned char)100}});
			pending_.push({off, seq_++, {(unsigned char)(0x80 | ch), key, 0}});
			if (last) *last = std::max(*last, off);
		}
		return true;
	}

	// A control pattern's parameter and sample names, by the ids of the internal messages that
	// carry them to the audio thread: kTagParam with a name's id and a float's first 7 bits,
	// kTagMore twice with the other 25, kTagTrigger with a sample key's id. Ids are given on
	// the evaluator thread before the messages that use them, and never reused, so the audio
	// thread reads the names without a lock. The id, or -1 once the table is full.
	static constexpr unsigned char kTagParam = 0xF4, kTagMore = 0xF5, kTagTrigger = 0xFD;
	// writeControls' records that are not MIDI (lib/control.fk)
	static constexpr unsigned char kRecordName = 0xF4, kRecordParam = 0xF5, kRecordTrigger = 0xFD;
	static constexpr int kParamNames = 128, kSampleKeys = 4096;
	char paramNames_[kParamNames][32] = {};
	char sampleKeys_[kSampleKeys][64] = {}; // "s.bd:3"
	funk_controls controls_ = {}; // step's (docs/dev/controls-in.md)
	int oscFds_[8] = {}, nOsc_ = 0;  // controls' p.osc ports
	bool ccOn_ = false, paramsOn_ = false;
	std::atomic<int16_t> ccIn_[16][128] = {};          // value + 1 since last taken, from the audio thread
	std::atomic<double> paramIn_[kControlParams] = {}; // from the host's audio or main thread

	// After controls may have changed: its sources, from scratch. On the evaluator's thread.
	void bindControls(std::string& out)
	{
		for (int i = 0; i < nOsc_; i++) funk_osc_close(oscFds_[i]);
		nOsc_ = 0, ccOn_ = paramsOn_ = false;
		long kept = 0; // setF's values stay, as no source sets them
		for (long i = 0; i < controls_.n; i++)
			if (controls_.e[i].kind == 3) controls_.e[kept++] = controls_.e[i];
		controls_.n = kept;
		long ins[8], n = 0, arg = (long)ins;
		if (!session_.eval("controlIns buf = p.writeControlIns (plusPtr nullPtr buf) controls", out) || !funk_call(session_.handle(), "controlIns", 1, &arg, &n)) {
			out += "funk-live: controls is not used: it must be a [p.ControlIn]\n";
			return;
		}
		for (long i = 0; i < n && i < 8; i++) {
			if (ins[i] == -1) ccOn_ = true;
			else if (ins[i] == -2) paramsOn_ = true;
			else if ((oscFds_[nOsc_] = funk_osc_open((int)ins[i])) >= 0) nOsc_++;
			else out += "funk-live: cannot listen for OSC on port " + std::to_string(ins[i]) + "\n";
		}
	}
	double patternCycle_ = 0;     // the cycle pat last changed at, for trigger
	std::unordered_map<std::string, int> paramIds_, sampleIds_;
	static int internName(std::unordered_map<std::string, int>& ids, char* table, int cap, size_t width, const std::string& name)
	{
		const auto found = ids.find(name);
		if (found != ids.end()) return found->second;
		const int id = (int)ids.size();
		if (id >= cap || name.size() >= width) return -1;
		memcpy(table + id * width, name.c_str(), name.size() + 1);
		ids.emplace(name, id);
		return id;
	}
	// The audio thread's: the parameters before the next note-on or trigger.
	struct {
		const char* names[32];
		float values[32];
		int n = 0, id = 0, part = 0;
		uint32_t bits = 0;
	} params_;

	Session session_;
	// The player, built at the first activation; voices and player are the audio thread's
	// from then on. The rest is funk's thread's.
	struct {
		funk_player* player = nullptr;
		funk_voices* voices = nullptr;
		void* kernels = nullptr;
		std::vector<void*> compiled; // oldest first
		double rate = 0.;
		uint32_t maxFrames = 0;
		bool ready = false;   // audioPlayer and playsig are defined
		bool haveSig = false; // sig is defined, and plays once ready
		bool haveDirt = false; // dirt is defined, and its templates load once ready
	} audio_;
	bool live_ = false, looping_ = false; // looping_: pat or the slots, each window from grid_
	bool patLoops_ = false, haveSlots_ = false; // haveSlots_: a slot or a `once` pattern exists
	SlotHost slotHost_;
	bool stepControls_ = false, onceControls_ = false; // step's or stepOnce's pattern is of Controls
	double grid_ = 0.; // pat's next window, in script ms
	uint64_t seq_ = 0;
	std::priority_queue<Msg, std::vector<Msg>, std::greater<Msg>> pending_;
	long buf_[3 * kCap];
};

} // namespace

// lib/stream.fk's host functions (stream.h), for the instance whose funk thread calls them. The
// DAW owns the tempo and the transport: a cycle is kCycleMs of script time, a bar; setcps and
// setCycle change nothing, and the evaluation says so.
extern "C" {
double funk_stream_now(void) { return tSlotHost ? tSlotHost->nextMs / kCycleMs : 0.; }
double funk_stream_cycle_now(void) { return funk_stream_now(); }
double funk_stream_cps(void) { return 1000. / kCycleMs; }
void funk_stream_set_cps(double) { if (tSlotHost) tSlotHost->tempoAsked = true; }
void funk_stream_set_cycle(double) { if (tSlotHost) tSlotHost->tempoAsked = true; }
int funk_stream_control(const char* name, void* stable)
{
	funk_control* c = tSlotHost ? funk_control_at(tSlotHost->controls, name) : nullptr;
	if (!c) return 0;
	c->kind = 3, c->num.i = (int64_t)(intptr_t)stable;
	return 1;
}
void* funk_stream_controls(void) { return tSlotHost ? tSlotHost->controls->e : nullptr; }
long funk_stream_ncontrols(void) { return tSlotHost ? tSlotHost->controls->n : 0; }
}

const LanguageInfo kLanguage = {
	"com.github.shakfu.funk.funk-live",
	"funk-live",
	"funk patterns, live",
	"FunkLiveEditor",
	"FUNK_LIVE_CLAP_UDP_PORT",
	57170,
	{EvalSyntax::kParagraphs, "--", "\"'"},
	kDefaultCode,
	[]() -> std::unique_ptr<Language> {
		auto lang = std::make_unique<FunkLanguage>();
		if (!lang->ok()) return nullptr;
		return lang;
	},
	kChannels,
#ifdef FUNK_HIGHLIGHT
	FunkHighlight,
#else
	nullptr,
#endif
	"FUNK_LIVE_CLAP_SIM",
	kControlParams,
};
