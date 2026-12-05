// A midi-lang as a CLAP note effect: code from the editor or UDP runs on an evaluator thread,
// and its MIDI goes to the host on one note output port. Adapted from sapf's examples/clap.
//
// Modes:
//   clip (default) - an evaluation runs at once in script time and becomes a clip: its events in
//                    beats, looped over the host timeline while the transport plays. It follows
//                    tempo, seeks, loops and offline renders, and is saved with the project.
//   live           - code plays as it runs: script time waits for the frames the host renders.
//
// Threads:
//   main      - CLAP lifecycle, editor, state
//   audio     - process() plays the clip or the live queue; it blocks only in live mode while
//               rendering offline, until the evaluator has queued the block's events
//   evaluator - owns the interpreter; runs jobs in order, and between jobs, live voices
//   udp       - receives datagrams, waits for the evaluator, replies with the output
//
// Each instance has its own Language, so its own interpreter.

#include "editor.hpp"
#include "editor_logic.hpp"
#include "language.hpp"
#include "simulator.hpp"
#include "timeline.hpp"
#include "udp_server.hpp"

#include "midi_clock.h"

#include <clap/clap.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace {

const size_t kMaxPendingLog = 1 << 20;
const auto kUdpReplyTimeout = std::chrono::seconds(10);
const double kMaxClipBeats = 1024.;
const size_t kMaxClipEvents = 200000;
const double kLiveLookaheadSeconds = 0.05; // how far live code runs ahead of the host
const auto kOfflineWaitLimit = std::chrono::seconds(10);
const double kNever = std::numeric_limits<double>::infinity();
std::atomic<int> gInstances{0}; // numbers the simulator's instances in its log


const char* const kFeatures[] = {
	CLAP_PLUGIN_FEATURE_NOTE_EFFECT,
	nullptr,
};
const char* const kInstrumentFeatures[] = {
	CLAP_PLUGIN_FEATURE_INSTRUMENT,
	CLAP_PLUGIN_FEATURE_SYNTHESIZER,
	CLAP_PLUGIN_FEATURE_NOTE_EFFECT,
	nullptr,
};

clap_plugin_descriptor_t gDescriptor = {
	CLAP_VERSION_INIT,
	nullptr, // id, name, description: set in entry_init from kLanguage
	nullptr,
	"shakfu",
	"https://github.com/shakfu/funk",
	"",
	"",
	MIDI_LANGS_VERSION,
	nullptr,
	kFeatures,
};

uint16_t ConfiguredUdpPort(bool* fromEnv)
{
	const char* env = getenv(kLanguage.udpPortEnv);
	*fromEnv = env != nullptr;
	if (!env) return kLanguage.udpPort;
	long port = strtol(env, nullptr, 10);
	return (port > 0 && port < 65536) ? (uint16_t)port : kLanguage.udpPort;
}

// State the evaluator and audio threads share.
struct Timeline {
	std::atomic<Clip*> nextClip{nullptr};    // evaluator -> audio
	std::atomic<Clip*> retiredClip{nullptr}; // audio -> evaluator, which frees it
	SpscRing<LiveEvent, 16384> liveQueue;    // evaluator -> audio
	std::atomic<uint32_t> gen{0};            // bumped by stop
	std::atomic<bool> cancel{false};         // stop the running code
	std::atomic<bool> silence{false};        // and, from the editor, the sound
	std::atomic<bool> unsave{false};         // a stop from the audio thread: the evaluator clears saved
	std::atomic<bool> live{false};
	std::atomic<bool> offline{false};
	std::atomic<double> barBeats{4.};
	std::atomic<double> horizon{0.};      // live: beat the evaluator may run ahead to
	std::atomic<double> frontier{kNever}; // live: every event before this beat is queued

	// The clip state saves: the last one published or loaded, none after a stop.
	void setSaved(const Clip& clip)
	{
		std::lock_guard<std::mutex> lock(savedMutex);
		saved = clip;
	}

	// The evaluator's half of a stop from the audio thread.
	void unsaveIfStopped()
	{
		std::lock_guard<std::mutex> lock(savedMutex);
		if (unsave.exchange(false)) saved = Clip();
	}

	// A loaded clip replaces a clear still pending from an earlier reset.
	void load(const Clip& clip)
	{
		std::lock_guard<std::mutex> lock(savedMutex);
		unsave = false;
		saved = clip;
	}

	std::mutex savedMutex;
	Clip saved;
};

// Runs code on one thread in submission order, with a midi_sink installed there.
class Evaluator {
public:
	using Reply = std::shared_ptr<std::promise<std::string>>;
	using Log = std::function<void(const std::string&)>;

	Evaluator(Timeline& timeline, Log log) : tl_(timeline), log_(std::move(log))
	{
		std::promise<bool> started;
		std::future<bool> ok = started.get_future();
		thread_ = std::thread([this, p = std::move(started)]() mutable { loop(p); });
		ok_ = ok.get();
	}

	~Evaluator()
	{
		{
			std::lock_guard<std::mutex> lock(mutex_);
			quit_ = true;
		}
		tl_.cancel = true; // ends a running evaluation at its next send, sleep or interpreter check
		cv_.notify_one();
		thread_.join();
		for (Job& job : jobs_) {
			if (job.reply) job.reply->set_value("error: evaluator stopped\n");
		}
		delete tl_.nextClip.exchange(nullptr);
		delete tl_.retiredClip.exchange(nullptr);
	}

	bool ok() const { return ok_; }
	Language* language() const { return lang_.get(); } // made before the constructor returns

	void eval(std::string code, Reply reply = nullptr)
	{
		{
			std::lock_guard<std::mutex> lock(mutex_);
			jobs_.push_back({std::move(code), std::move(reply), tl_.gen});
			// Offline rendering waits for a queued job as for a running one.
			tl_.frontier = std::min(tl_.frontier.load(), tl_.horizon.load());
		}
		cv_.notify_one();
	}

	// Stop: queued evaluations are dropped, not run after the stop.
	void dropQueued()
	{
		std::deque<Job> dropped;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			dropped.swap(jobs_);
		}
		for (Job& job : dropped) {
			if (job.reply) job.reply->set_value("error: stopped\n");
		}
	}

	void notify() { cv_.notify_one(); }

private:
	struct Job {
		std::string code;
		Reply reply;
		uint32_t gen = 0; // stop generation when queued
	};

	void loop(std::promise<bool>& started)
	{
		midi_sink sink = {this, &Evaluator::Send, &Evaluator::Wait, &Evaluator::Cancelled, &Evaluator::Now};
		midi_sink_install(&sink);
		lang_ = kLanguage.create();
		started.set_value(lang_ != nullptr);
		if (!lang_) {
			midi_sink_install(nullptr);
			return;
		}
		for (;;) {
			Job job;
			bool haveJob = false;
			{
				std::unique_lock<std::mutex> lock(mutex_);
				if (!quit_ && jobs_.empty()) {
					// Live voices poll the host clock; otherwise wake to free retired clips.
					double wake;
					const bool voices = tl_.live && lang_->nextWake(&wake);
					tl_.frontier = voices ? wake / kScriptMsPerBeat : kNever;
					cv_.wait_for(lock, voices ? std::chrono::milliseconds(1) : std::chrono::milliseconds(50));
				}
				if (quit_) break;
				if (!jobs_.empty()) {
					job = std::move(jobs_.front());
					jobs_.pop_front();
					haveJob = true;
				}
			}
			delete tl_.retiredClip.exchange(nullptr);
			tl_.unsaveIfStopped();
			if (tl_.cancel.exchange(false)) lang_->stopVoices();
			if (tl_.silence.exchange(false)) {
				std::string out;
				lang_->stopSound(out);
				if (!out.empty()) log_(out);
			}
			if (haveJob && job.gen != tl_.gen) {
				// A stop came after this job was queued
				if (job.reply) job.reply->set_value("error: stopped\n");
			} else if (haveJob) {
				run(job);
			}
			else if (tl_.live) resumeDueVoices();
		}
		lang_->stopVoices();
		lang_.reset();
		midi_sink_install(nullptr);
	}

	void run(Job& job)
	{
		std::string out;
		jobGen_ = job.gen;
		capped_ = false;
		lang_->setLive(tl_.live);
		if (tl_.live) {
			// New code starts where the host will be when its first events can still play on time.
			midi_clock_set_ms(tl_.horizon * kScriptMsPerBeat);
			tl_.frontier = midi_clock_ms() / kScriptMsPerBeat;
			lang_->eval(job.code, out);
		} else {
			lang_->stopVoices();
			clipEvents_.clear();
			midi_clock_set_ms(0.);
			lang_->eval(job.code, out);
			double t;
			while (!Cancelled(this) && lang_->nextWake(&t)) {
				midi_clock_wait_until(t);
				if (Cancelled(this)) break;
				lang_->resume(t, out);
			}
			lang_->stopVoices();
			if (capped_) {
				out += "stopped: clips are limited to " + std::to_string((int)kMaxClipBeats) + " beats and "
				     + std::to_string(kMaxClipEvents) + " events; use Live for code that does not end\n";
			} else if (!clipEvents_.empty() && tl_.gen == jobGen_) {
				out += publish(MakeClip(std::move(clipEvents_), tl_.barBeats));
			}
			clipEvents_.clear();
		}
		log_(out);
		if (job.reply) job.reply->set_value(std::move(out));
	}

	// Returns a summary for the output.
	std::string publish(Clip clip)
	{
		char summary[96];
		snprintf(summary, sizeof(summary), "clip: %zu events, %g beats\n", clip.events.size(), clip.length);
		tl_.setSaved(clip);
		delete tl_.retiredClip.exchange(nullptr);
		delete tl_.nextClip.exchange(new Clip(std::move(clip)));
		return summary;
	}

	void resumeDueVoices()
	{
		double t;
		if (!lang_->nextWake(&t) || t / kScriptMsPerBeat > tl_.horizon) return;
		jobGen_ = tl_.gen;
		std::string out;
		lang_->resume(t, out);
		if (!out.empty()) log_(out);
	}

	// --- midi_sink ---------------------------------------------------------

	static void Send(void* user, double ms, const unsigned char* msg, size_t len)
	{
		auto* self = static_cast<Evaluator*>(user);
		if (Cancelled(user) || len < 1 || len > 3) return; // sysex is not supported
		MidiEvent e{ms / kScriptMsPerBeat, {0, 0, 0}, (uint8_t)len};
		memcpy(e.data, msg, len);
		if (!self->tl_.live) {
			if (self->clipEvents_.size() >= kMaxClipEvents) self->capped_ = true;
			else self->clipEvents_.push_back(e);
			return;
		}
		while (!self->tl_.liveQueue.push({e, self->jobGen_})) {
			if (Cancelled(user)) return;
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	}

	static void Wait(void* user, double ms)
	{
		auto* self = static_cast<Evaluator*>(user);
		const double beat = ms / kScriptMsPerBeat;
		if (!self->tl_.live) {
			if (beat > kMaxClipBeats) self->capped_ = true;
			return;
		}
		self->tl_.frontier = beat;
		while (beat > self->tl_.horizon && !Cancelled(user)) {
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	}

	// Live, where run starts new code; a clip's time is all virtual.
	static double Now(void* user)
	{
		auto* self = static_cast<Evaluator*>(user);
		return self->tl_.live ? self->tl_.horizon * kScriptMsPerBeat : 0.;
	}

	static int Cancelled(void* user)
	{
		auto* self = static_cast<Evaluator*>(user);
		return self->tl_.cancel || self->capped_;
	}

	Timeline& tl_;
	Log log_;
	std::unique_ptr<Language> lang_;
	std::vector<MidiEvent> clipEvents_;
	uint32_t jobGen_ = 0;
	std::atomic<bool> capped_{false}; // read by language watchers (guile) on their own threads
	bool ok_ = false;
	std::mutex mutex_;
	std::condition_variable cv_;
	std::deque<Job> jobs_;
	bool quit_ = false;
	std::thread thread_;
};

class Plugin {
public:
	explicit Plugin(const clap_host_t* host) : host_(host)
	{
		plugin_.desc = &gDescriptor;
		plugin_.plugin_data = this;
		plugin_.init = [](const clap_plugin_t* p) { return self(p)->init(); };
		plugin_.destroy = [](const clap_plugin_t* p) { delete self(p); };
		plugin_.activate = [](const clap_plugin_t* p, double rate, uint32_t, uint32_t maxFrames) {
			self(p)->sampleRate_ = rate;
			return !kLanguage.audioChannels || self(p)->evaluator_->language()->audioActivate(rate, maxFrames);
		};
		plugin_.deactivate = [](const clap_plugin_t* p) {
			if (kLanguage.audioChannels) self(p)->evaluator_->language()->audioDeactivate();
		};
		plugin_.start_processing = [](const clap_plugin_t*) { return true; };
		plugin_.stop_processing = [](const clap_plugin_t*) {};
		plugin_.reset = [](const clap_plugin_t* p) { self(p)->stopFromAudio(); };
		plugin_.process = [](const clap_plugin_t* p, const clap_process_t* process) {
			const auto started = std::chrono::steady_clock::now();
			const clap_process_status status = self(p)->process(process);
			self(p)->timeBlock(process->frames_count, std::chrono::steady_clock::now() - started);
			return status;
		};
		plugin_.get_extension = [](const clap_plugin_t* p, const char* id) { return self(p)->extension(id); };
		plugin_.on_main_thread = [](const clap_plugin_t*) {};
	}

	~Plugin()
	{
		// Before the evaluator, which the simulator's thread queues code on.
		std::unique_ptr<Simulator> sim;
		{
			std::lock_guard<std::mutex> lock(logMutex_);
			sim = std::move(sim_);
		}
		sim.reset();
		udp_.stop();
		destroyEditor();
		evaluator_.reset();
		delete clip_;
	}

	const clap_plugin_t* clapPlugin() const { return &plugin_; }

private:
	static Plugin* self(const clap_plugin_t* p) { return static_cast<Plugin*>(p->plugin_data); }

	bool init()
	{
		evaluator_ = std::make_unique<Evaluator>(tl_, [this](const std::string& text) { log(text); });
		if (!evaluator_->ok()) {
			fprintf(stderr, "%s: the interpreter failed to start\n", kLanguage.name);
			return false;
		}
		udpPort_ = ConfiguredUdpPort(&udpFromEnv_);
		setUdp(udpFromEnv_);
		startSimulator();
		return true;
	}

	// Simulator mode, if its variables are set: steps play live, as in a set.
	void startSimulator()
	{
		SimConfig config;
		std::string error;
		if (!SimConfigFromEnv(kLanguage.simEnv, &config, &error)) return;
		if (!error.empty()) log(error);
		if (kLanguage.syntax.lineComment) config.lineComment = kLanguage.syntax.lineComment;
		tl_.live = true;
		Simulator::Host host;
		host.eval = [this](const std::string& code) {
			log(Echo("sim> ", code));
			auto reply = std::make_shared<std::promise<std::string>>();
			std::future<std::string> result = reply->get_future();
			evaluator_->eval(code, reply);
			return result;
		};
		host.live = [this] { return tl_.live.load(); };
		host.stats = &blockStats_;
		auto sim = std::make_unique<Simulator>(config, ++gInstances, std::move(host));
		std::lock_guard<std::mutex> lock(logMutex_);
		sim_ = std::move(sim);
		logLocked("simulator: " + config.script + ", log " + config.log + "\n");
	}

	// The audio thread: process()'s time against the block's; offline blocks have no deadline.
	void timeBlock(uint32_t frames, std::chrono::steady_clock::duration took)
	{
		if (frames == 0 || sampleRate_ <= 0. || tl_.offline) return;
		const uint64_t ns = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(took).count();
		blockStats_.add(ns, (uint64_t)(frames * 1e9 / sampleRate_));
	}

	// Stops the running code and its voices; the audio thread releases every held note.
	void stop()
	{
		tl_.cancel = true;
		tl_.gen++;
		tl_.setSaved(Clip());
		if (evaluator_) {
			evaluator_->dropQueued();
			evaluator_->notify();
		}
	}

	// CLAP calls reset on the audio thread: atomics only. The evaluator, awake
	// within 50 ms, drops the jobs queued before it and clears the saved clip.
	void stopFromAudio()
	{
		tl_.cancel = true;
		tl_.gen++;
		tl_.unsave = true;
	}

	void stopFromEditor()
	{
		tl_.silence = true;
		stop();
	}

	// --- audio --------------------------------------------------------------

	clap_process_status process(const clap_process_t* process)
	{
		const clap_output_events_t* out = process->out_events;
		const uint32_t frames = process->frames_count;
		Language* audio = kLanguage.audioChannels ? evaluator_->language() : nullptr;
		if ((!out && !audio) || frames == 0 || sampleRate_ <= 0.) return CLAP_PROCESS_CONTINUE;
		// An instrument's notes, the host's and its own, go to audio in time order once all are known.
		notes_.clear();
		if (kLanguage.params) takeParams(process->in_events);
		if (audio) takeNoteInput(process->in_events, frames);
		auto emit = [this, out, audio](uint32_t offset, const uint8_t* data, uint8_t size) {
			if (audio && size == 3) notes_.add(offset, data);
			if (!out || Notes::internal(data[0])) return;
			clap_event_midi_t ev{};
			ev.header.size = sizeof(ev);
			ev.header.time = offset;
			ev.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
			ev.header.type = CLAP_EVENT_MIDI;
			ev.port_index = 0;
			memcpy(ev.data, data, size);
			out->try_push(out, &ev.header);
		};

		const clap_event_transport_t* tr = process->transport;
		const double tempo = (tr && (tr->flags & CLAP_TRANSPORT_HAS_TEMPO) && tr->tempo > 0.) ? tr->tempo : 120.;
		const double beatsPerFrame = tempo / 60. / sampleRate_;
		if (tr && (tr->flags & CLAP_TRANSPORT_HAS_TIME_SIGNATURE) && tr->tsig_num > 0 && tr->tsig_denom > 0) {
			tl_.barBeats = tr->tsig_num * 4. / tr->tsig_denom;
		}

		const uint32_t gen = tl_.gen;
		if (gen != gen_) {
			gen_ = gen;
			clipMuted_ = true;
			clipPlayer_.stop(emit);
			livePlayer_.stop(emit);
		}
		if (!tl_.retiredClip.load()) {
			if (Clip* next = tl_.nextClip.exchange(nullptr)) {
				tl_.retiredClip = clip_;
				clip_ = next;
				clipMuted_ = false;
			}
		}

		// Clip: on the host's timeline; without one, on our own from activation, as if playing.
		const bool hostTimeline = tr && (tr->flags & CLAP_TRANSPORT_HAS_BEATS_TIMELINE);
		const bool playing = !hostTimeline || (tr->flags & CLAP_TRANSPORT_IS_PLAYING);
		const double songBeat = hostTimeline ? (double)tr->song_pos_beats / CLAP_BEATTIME_FACTOR : freeBeat_;
		const bool clipMode = !tl_.live;
		clipPlayer_.render(clipMode && !clipMuted_ ? clip_ : nullptr, playing, {songBeat, beatsPerFrame, frames}, emit);
		freeBeat_ += frames * beatsPerFrame;

		// Live: on our own timeline, which runs whether or not the transport plays.
		const BlockTime live{liveBeat_, beatsPerFrame, frames};
		tl_.horizon = live.end() + kLiveLookaheadSeconds * tempo / 60.;
		if (tl_.live && tl_.offline) {
			const auto deadline = std::chrono::steady_clock::now() + kOfflineWaitLimit;
			evaluator_->notify();
			while (tl_.frontier < live.end() && std::chrono::steady_clock::now() < deadline) {
				std::this_thread::sleep_for(std::chrono::microseconds(200));
			}
		}
		livePlayer_.render(tl_.liveQueue, gen, live, emit);
		liveBeat_ = live.end();

		if (audio) {
			notes_.sort();
			for (uint32_t i = 0; i < notes_.n; ++i) audio->audioNote(notes_.a[i].offset, notes_.a[i].data);
		}
		if (audio && process->audio_outputs_count > 0 && process->audio_outputs[0].data32) {
			const clap_audio_buffer_t& port = process->audio_outputs[0];
			audio->audioRender(port.data32, port.channel_count, frames);
			process->audio_outputs[0].constant_mask = 0;
		}
		return CLAP_PROCESS_CONTINUE;
	}

	// The host's notes, from the note input port, as MIDI note-ons and note-offs.
	void takeNoteInput(const clap_input_events_t* in, uint32_t frames)
	{
		const uint32_t count = in ? in->size(in) : 0;
		for (uint32_t i = 0; i < count; ++i) {
			const clap_event_header_t* h = in->get(in, i);
			if (h->space_id != CLAP_CORE_EVENT_SPACE_ID) continue;
			const uint32_t offset = std::min(h->time, frames - 1);
			if (h->type == CLAP_EVENT_MIDI) {
				const auto* m = reinterpret_cast<const clap_event_midi_t*>(h);
				const uint8_t kind = m->data[0] & 0xF0;
				if (kind != 0x80 && kind != 0x90) {
					if (Language* language = evaluator_->language()) language->midiIn(m->data);
					continue;
				}
				notes_.add(offset, m->data);
			} else if (h->type == CLAP_EVENT_NOTE_ON || h->type == CLAP_EVENT_NOTE_OFF || h->type == CLAP_EVENT_NOTE_CHOKE) {
				const auto* e = reinterpret_cast<const clap_event_note_t*>(h);
				if (e->key < 0 || e->key > 127) continue; // -1: every key, which a note-on never is
				const uint8_t channel = e->channel >= 0 && e->channel < 16 ? (uint8_t)e->channel : 0;
				const bool on = h->type == CLAP_EVENT_NOTE_ON;
				const uint8_t vel = on ? (uint8_t)std::clamp((int)std::lround(e->velocity * 127.), 1, 127) : 0;
				const uint8_t data[3] = {(uint8_t)((on ? 0x90 : 0x80) | channel), (uint8_t)e->key, vel};
				notes_.add(offset, data);
			}
		}
	}

	// --- output -------------------------------------------------------------

	void log(const std::string& text)
	{
		std::lock_guard<std::mutex> lock(logMutex_);
		logLocked(text);
	}

	void logLocked(const std::string& text)
	{
		if (pendingLog_.size() < kMaxPendingLog) pendingLog_ += text;
		if (sim_) sim_->output(text);
	}

	std::string drainLog()
	{
		std::lock_guard<std::mutex> lock(logMutex_);
		std::string out;
		out.swap(pendingLog_);
		return out;
	}

	// --- input --------------------------------------------------------------

	static std::string Echo(const char* prompt, const std::string& code)
	{
		return std::string(prompt) + code + (code.empty() || code.back() != '\n' ? "\n" : "");
	}

	void evalFromEditor(const std::string& code)
	{
		log(Echo("> ", code));
		evaluator_->eval(code);
	}

	std::string evalFromUdp(const std::string& code)
	{
		log(Echo("udp> ", code));
		auto reply = std::make_shared<std::promise<std::string>>();
		std::future<std::string> result = reply->get_future();
		evaluator_->eval(code, reply);
		if (result.wait_for(kUdpReplyTimeout) != std::future_status::ready) {
			return "busy: evaluation still running\n";
		}
		std::string out = result.get();
		return out.empty() ? "ok\n" : out;
	}

	void setUdp(bool on)
	{
		udp_.stop();
		if (on) {
			on = udp_.start(udpPort_, [this](const std::string& msg) { return evalFromUdp(msg); });
			log(on ? "listening on UDP 127.0.0.1:" + std::to_string(udpPort_) + "\n"
			       : "could not bind UDP port " + std::to_string(udpPort_) + "\n");
		}
		udpOn_ = on;
		if (editor_) editor_->setUdpState(on);
	}

	// Switching mode releases what the other mode was playing.
	void setLive(bool on)
	{
		if (on == tl_.live) return;
		tl_.live = on;
		stop();
	}

	// --- extensions ---------------------------------------------------------

	const void* extension(const char* id)
	{
		// The editor's Stop, for test_clap_host, which has no editor.
		static const struct { void (*stop)(const clap_plugin_t*); } kEditorStop = {[](const clap_plugin_t* p) { self(p)->stopFromEditor(); }};
		if (!strcmp(id, "funk.editor-stop")) return &kEditorStop;
		if (!strcmp(id, CLAP_EXT_NOTE_PORTS)) return &kNotePorts;
		if (!strcmp(id, CLAP_EXT_AUDIO_PORTS)) return &kAudioPorts;
		if (!strcmp(id, CLAP_EXT_STATE)) return &kState;
		if (!strcmp(id, CLAP_EXT_RENDER)) return &kRender;
		if (!strcmp(id, CLAP_EXT_GUI)) return &kGui;
		if (!strcmp(id, CLAP_EXT_TIMER_SUPPORT)) return &kTimer;
		if (!strcmp(id, CLAP_EXT_PARAMS) && kLanguage.params) return &kParams;
		return nullptr;
	}

	static const clap_plugin_note_ports_t kNotePorts;
	static const clap_plugin_audio_ports_t kAudioPorts;
	static const clap_plugin_state_t kState;
	static const clap_plugin_render_t kRender;
	static const clap_plugin_gui_t kGui;
	static const clap_plugin_timer_support_t kTimer;
	static const clap_plugin_params_t kParams;

	// The parameters' values, for the host to read back, and the language's.
	std::atomic<double> params_[64] = {};

	void takeParams(const clap_input_events_t* in)
	{
		const uint32_t count = in ? in->size(in) : 0;
		Language* language = evaluator_->language();
		for (uint32_t i = 0; i < count; ++i) {
			const clap_event_header_t* h = in->get(in, i);
			if (h->space_id != CLAP_CORE_EVENT_SPACE_ID || h->type != CLAP_EVENT_PARAM_VALUE) continue;
			const auto* e = reinterpret_cast<const clap_event_param_value_t*>(h);
			if (e->param_id >= kLanguage.params || e->param_id >= 64) continue;
			params_[e->param_id] = e->value;
			if (language) language->param(e->param_id, e->value);
		}
	}

	// State: version byte, flags byte, u64 text length, editor text, clip (timeline.hpp).
	// "No wrap" is a flag so a zero flags byte means the defaults. The UDP flag is
	// restored only when the port's variable is set, as that turns UDP on at init anyway.
	enum : char { kStateUdp = 1, kStateNoWrap = 2, kStateLive = 4 };
	static const char kStateVersion = 1;

	bool saveState(const clap_ostream_t* stream)
	{
		std::string data;
		data += kStateVersion;
		data += (char)((udpOn_ ? kStateUdp : 0) | (wrap_ ? 0 : kStateNoWrap) | (tl_.live ? kStateLive : 0));
		const uint64_t textLen = editorText_.size();
		for (int i = 0; i < 8; ++i) data += (char)(uint8_t)(textLen >> (8 * i));
		data += editorText_;
		{
			std::lock_guard<std::mutex> lock(tl_.savedMutex);
			WriteClip(data, tl_.saved);
		}
		size_t written = 0;
		while (written < data.size()) {
			int64_t n = stream->write(stream, data.data() + written, data.size() - written);
			if (n <= 0) return false;
			written += (size_t)n;
		}
		return true;
	}

	bool loadState(const clap_istream_t* stream)
	{
		std::string data;
		char buf[4096];
		for (;;) {
			int64_t n = stream->read(stream, buf, sizeof(buf));
			if (n < 0) return false;
			if (n == 0) break;
			data.append(buf, (size_t)n);
		}
		if (data.size() < 10 || data[0] != kStateVersion) return false;
		uint64_t textLen = 0;
		for (int i = 0; i < 8; ++i) textLen |= (uint64_t)(uint8_t)data[2 + i] << (8 * i);
		if (textLen > data.size() - 10) return false;
		size_t pos = 10 + textLen;
		Clip clip;
		if (!ReadClip(data, pos, clip)) return false;

		const char flags = data[1];
		editorText_ = data.substr(10, textLen);
		wrap_ = !(flags & kStateNoWrap);
		setLive(flags & kStateLive);
		if (editor_) {
			editor_->setText(editorText_);
			editor_->setWrap(wrap_);
			editor_->setLive(tl_.live);
		}
		// Without it, a project file could open an evaluator to every local process.
		if (udpFromEnv_) setUdp(flags & kStateUdp);
		tl_.load(clip);
		delete tl_.nextClip.exchange(clip.events.empty() ? nullptr : new Clip(std::move(clip)));
		return true;
	}

	bool createEditor()
	{
		EditorCallbacks callbacks;
		callbacks.eval = [this](const std::string& code) { evalFromEditor(code); };
		callbacks.stop = [this] { stopFromEditor(); };
		callbacks.setUdp = [this](bool on) { setUdp(on); };
		callbacks.setWrap = [this](bool on) { wrap_ = on; };
		callbacks.setLive = [this](bool on) { setLive(on); };
		callbacks.textChanged = [this](const std::string& text) { editorText_ = text; };
		callbacks.drainLog = [this] { return drainLog(); };
		editor_ = CreateEditor(std::move(callbacks), EditorState{editorText_, udpOn_, wrap_, tl_.live, udpPort_}, kLanguage);
		if (!editor_) return false;
		ReaperAddTextFields((const ReaperInfo*)host_->get_extension(host_, "cockos.reaper_extension"), this,
		                    [this](const void* window) { return editor_->isTextField(window); });
		// The host timer drives the editor; on X11 nothing else dispatches its events.
		auto* timers = (const clap_host_timer_support_t*)host_->get_extension(host_, CLAP_EXT_TIMER_SUPPORT);
		if (!timers || !timers->register_timer(host_, 16, &timerId_)) {
			timerId_ = CLAP_INVALID_ID;
			if (!strcmp(EditorWindowApi(), CLAP_WINDOW_API_X11)) log("host has no timer support; the editor will not update\n");
		}
		return true;
	}

	void destroyEditor()
	{
		ReaperRemoveTextFields(this);
		if (timerId_ != CLAP_INVALID_ID) {
			auto* timers = (const clap_host_timer_support_t*)host_->get_extension(host_, CLAP_EXT_TIMER_SUPPORT);
			if (timers) timers->unregister_timer(host_, timerId_);
			timerId_ = CLAP_INVALID_ID;
		}
		editor_.reset();
	}

	clap_plugin_t plugin_{};
	const clap_host_t* host_;
	Timeline tl_;
	std::unique_ptr<Evaluator> evaluator_;
	UdpServer udp_;
	std::unique_ptr<Editor> editor_;
	clap_id timerId_ = CLAP_INVALID_ID;
	std::string editorText_ = kLanguage.defaultCode;
	uint16_t udpPort_ = 0;
	bool udpOn_ = false;
	bool udpFromEnv_ = false; // the port's variable is set: UDP was turned on at init
	bool wrap_ = true;
	unsigned width_ = kEditorWidth, height_ = kEditorHeight;
	double sampleRate_ = 0.;

	// Audio thread only.
	Clip* clip_ = nullptr;
	bool clipMuted_ = false;
	uint32_t gen_ = 0;
	double freeBeat_ = 0.;
	double liveBeat_ = 0.;
	ClipPlayer clipPlayer_;
	// A block's note-ons and note-offs for Language::audioNote, and a language's internal messages,
	// which reach it in their place but not the host; ones past the capacity are dropped.
	struct Notes {
		// Undefined in MIDI 1.0: 0xF4 and 0xF5 system common, 0xFD real time.
		static bool internal(uint8_t status) { return status == 0xF4 || status == 0xF5 || status == 0xFD; }
		struct Note {
			uint32_t offset;
			uint8_t data[3];
		};
		Note a[1024];
		uint32_t n = 0;
		void clear() { n = 0; }
		void add(uint32_t offset, const uint8_t* data)
		{
			const uint8_t status = data[0] & 0xF0;
			if ((status != 0x80 && status != 0x90 && !internal(data[0])) || n == sizeof a / sizeof a[0]) return;
			a[n++] = {offset, {data[0], data[1], data[2]}};
		}
		void sort() // by offset, stable; insertion: no allocation, and the notes come nearly in order
		{
			for (uint32_t i = 1; i < n; ++i)
				for (uint32_t j = i; j > 0 && a[j - 1].offset > a[j].offset; --j) std::swap(a[j - 1], a[j]);
		}
	} notes_;
	LivePlayer livePlayer_;

	std::mutex logMutex_;
	std::string pendingLog_;
	std::unique_ptr<Simulator> sim_; // under logMutex_, which log() tees to it under
	BlockStats blockStats_;
};

// One MIDI output; an instrument also takes notes, which play its audio.
const clap_plugin_note_ports_t Plugin::kNotePorts = {
	[](const clap_plugin_t*, bool isInput) -> uint32_t { return isInput ? (kLanguage.audioChannels ? 1 : 0) : 1; },
	[](const clap_plugin_t*, uint32_t index, bool isInput, clap_note_port_info_t* info) {
		if (index != 0 || (isInput && !kLanguage.audioChannels)) return false;
		info->id = isInput ? 1 : 0;
		info->supported_dialects = isInput ? CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI : CLAP_NOTE_DIALECT_MIDI;
		info->preferred_dialect = isInput ? CLAP_NOTE_DIALECT_CLAP : CLAP_NOTE_DIALECT_MIDI;
		snprintf(info->name, sizeof(info->name), "%s", isInput ? "notes in" : "midi out");
		return true;
	},
};

// One output port when the language renders audio; none for a note effect.
const clap_plugin_audio_ports_t Plugin::kAudioPorts = {
	[](const clap_plugin_t*, bool isInput) -> uint32_t { return !isInput && kLanguage.audioChannels ? 1 : 0; },
	[](const clap_plugin_t*, uint32_t index, bool isInput, clap_audio_port_info_t* info) {
		if (isInput || index != 0 || !kLanguage.audioChannels) return false;
		const uint32_t channels = kLanguage.audioChannels;
		info->id = 0;
		snprintf(info->name, sizeof(info->name), "%s", "main");
		info->flags = CLAP_AUDIO_PORT_IS_MAIN;
		info->channel_count = channels;
		info->port_type = channels == 2 ? CLAP_PORT_STEREO : channels == 1 ? CLAP_PORT_MONO : nullptr;
		info->in_place_pair = CLAP_INVALID_ID;
		return true;
	},
};

// "p1" to "pN", 0 to 1, for the language's controls (docs/dev/controls-in.md)
const clap_plugin_params_t Plugin::kParams = {
	[](const clap_plugin_t*) -> uint32_t { return std::min<uint32_t>(kLanguage.params, 64); },
	[](const clap_plugin_t*, uint32_t index, clap_param_info_t* info) {
		if (index >= kLanguage.params || index >= 64) return false;
		*info = {};
		info->id = index;
		info->flags = CLAP_PARAM_IS_AUTOMATABLE;
		snprintf(info->name, sizeof(info->name), "p%u", index + 1);
		info->min_value = 0.;
		info->max_value = 1.;
		info->default_value = 0.;
		return true;
	},
	[](const clap_plugin_t* p, clap_id id, double* value) {
		if (id >= kLanguage.params || id >= 64) return false;
		*value = self(p)->params_[id];
		return true;
	},
	[](const clap_plugin_t*, clap_id id, double value, char* text, uint32_t size) {
		if (id >= kLanguage.params) return false;
		snprintf(text, size, "%.3f", value);
		return true;
	},
	[](const clap_plugin_t*, clap_id id, const char* text, double* value) {
		if (id >= kLanguage.params) return false;
		char* end;
		*value = strtod(text, &end);
		return end != text;
	},
	[](const clap_plugin_t* p, const clap_input_events_t* in, const clap_output_events_t*) { self(p)->takeParams(in); },
};

const clap_plugin_state_t Plugin::kState = {
	[](const clap_plugin_t* p, const clap_ostream_t* s) { return self(p)->saveState(s); },
	[](const clap_plugin_t* p, const clap_istream_t* s) { return self(p)->loadState(s); },
};

const clap_plugin_render_t Plugin::kRender = {
	[](const clap_plugin_t*) { return false; },
	[](const clap_plugin_t* p, clap_plugin_render_mode mode) {
		self(p)->tl_.offline = mode == CLAP_RENDER_OFFLINE;
		return true;
	},
};

const clap_plugin_gui_t Plugin::kGui = {
	// is_api_supported
	[](const clap_plugin_t*, const char* api, bool floating) {
		return !floating && !strcmp(api, EditorWindowApi());
	},
	// get_preferred_api
	[](const clap_plugin_t*, const char** api, bool* floating) {
		*api = EditorWindowApi();
		*floating = false;
		return true;
	},
	// create
	[](const clap_plugin_t* p, const char* api, bool floating) {
		return !floating && !strcmp(api, EditorWindowApi()) && self(p)->createEditor();
	},
	// destroy
	[](const clap_plugin_t* p) { self(p)->destroyEditor(); },
	// set_scale: pugl reads the platform scale factor itself
	[](const clap_plugin_t*, double) { return false; },
	// get_size
	[](const clap_plugin_t* p, uint32_t* w, uint32_t* h) {
		*w = self(p)->width_;
		*h = self(p)->height_;
		return true;
	},
	// can_resize
	[](const clap_plugin_t*) { return true; },
	// get_resize_hints
	[](const clap_plugin_t*, clap_gui_resize_hints_t* hints) {
		hints->can_resize_horizontally = true;
		hints->can_resize_vertically = true;
		hints->preserve_aspect_ratio = false;
		hints->aspect_ratio_width = 0;
		hints->aspect_ratio_height = 0;
		return true;
	},
	// adjust_size
	[](const clap_plugin_t*, uint32_t* w, uint32_t* h) {
		*w = std::max<uint32_t>(*w, 480);
		*h = std::max<uint32_t>(*h, 320);
		return true;
	},
	// set_size
	[](const clap_plugin_t* p, uint32_t w, uint32_t h) {
		Plugin* s = self(p);
		s->width_ = w;
		s->height_ = h;
		if (s->editor_) s->editor_->setSize(w, h);
		return true;
	},
	// set_parent
	[](const clap_plugin_t* p, const clap_window_t* window) {
		return self(p)->editor_ && self(p)->editor_->setParent(window);
	},
	// set_transient
	[](const clap_plugin_t*, const clap_window_t*) { return false; },
	// suggest_title
	[](const clap_plugin_t*, const char*) {},
	// show
	[](const clap_plugin_t* p) {
		if (!self(p)->editor_) return false;
		self(p)->editor_->show();
		return true;
	},
	// hide
	[](const clap_plugin_t* p) {
		if (!self(p)->editor_) return false;
		self(p)->editor_->hide();
		return true;
	},
};

const clap_plugin_timer_support_t Plugin::kTimer = {
	[](const clap_plugin_t* p, clap_id id) {
		Plugin* s = self(p);
		if (s->editor_ && id == s->timerId_) s->editor_->idle();
	},
};

// --- factory and entry ------------------------------------------------------

const clap_plugin_factory_t kFactory = {
	[](const clap_plugin_factory_t*) -> uint32_t { return 1; },
	[](const clap_plugin_factory_t*, uint32_t index) -> const clap_plugin_descriptor_t* {
		return index == 0 ? &gDescriptor : nullptr;
	},
	[](const clap_plugin_factory_t*, const clap_host_t* host, const char* id) -> const clap_plugin_t* {
		if (!clap_version_is_compatible(host->clap_version) || strcmp(id, gDescriptor.id)) return nullptr;
		return (new Plugin(host))->clapPlugin();
	},
};

} // namespace

extern "C" CLAP_EXPORT const clap_plugin_entry_t clap_entry = {
	CLAP_VERSION_INIT,
	[](const char*) {
		gDescriptor.id = kLanguage.id;
		gDescriptor.name = kLanguage.name;
		gDescriptor.description = kLanguage.description;
		if (kLanguage.audioChannels) gDescriptor.features = kInstrumentFeatures;
		return true;
	},
	[]() {},
	[](const char* factoryId) -> const void* {
		return strcmp(factoryId, CLAP_PLUGIN_FACTORY_ID) ? nullptr : &kFactory;
	},
};
