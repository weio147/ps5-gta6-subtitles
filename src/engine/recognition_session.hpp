#pragma once

#include "audfprint_extractor.hpp"
#include "conversation_engine.hpp"
#include "fp_index.hpp"
#include "mic_array_dsp.hpp"
#include "police_matcher.hpp"
#include "spectral_denoiser.hpp"
#include "tracker.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace gamesub {

enum class SensitivityMode : int {
    STANDARD = 0,
    BALANCED = 1,
    EXTREME = 2
};

enum class LibDomainRole : int {
    BACKGROUND = 0, // radio, music
    NPC = 1,        // npc dialogue
    POLICE = 2      // police dispatch
};

struct StepSnapshot {
    int state = 0;            // Active TrackerState: 0=SEARCHING, 1=SWITCHING, 2=LOCKED, 3=LOST
    uint32_t lib_index = 0;   // Active domain library index
    uint32_t track_n = 0;     // 1-based track ID, 0 if none
    double pos_sec = 0.0;     // Current position in track (seconds)
    double confidence = 0.0;
    int votes = 0;
    double level_db = -100.0;
    double match_ms = 0.0;
    int revision = 0;

    // Extended diagnostics
    int active_domain = 0;    // 0=Background(radio/music), 1=Foreground(npc/police)
    int match_stage = 0;      // 0=Fast2.35, 1=Long4.5, 2=EQ4Band, 3=MCRA, 4=DenseCont, 5=CtxScoped, 6=CtxPred, 7..10=Police
    int hit_view_id = 0;      // Index into active AudioViews (0=Beam_GCC/Ch0, 1=Beam_Coh, 2=Ch_best, 3=Ch_alt)
    std::string hit_view_name;
    int effective_channels = 1;
    int physical_channels = 1;
    bool fake_stereo = false;
    double tau_samples = 0.0;
    double tau_ms = 0.0;
    double coherence = 0.0;
    double voice_snr_db = 0.0;
    double step_ema_ms = 0.0;
    int throttle_level = 0;   // 0=Full, 1=Moderate, 2=Conservative
    int worker_threads = 0;
    bool ctx_active = false;
    int ctx_slot = 0;
    int ctx_total_slots = 0;
    std::string ctx_topic;
    int bg_state = 0;
    uint32_t bg_lib_index = 0;
    uint32_t bg_track_n = 0;
    double bg_pos_sec = 0.0;
};

/**
 * Orchestrates multi-microphone DSP (80 Hz HPF, GCC-PHAT beam, coherence dereverb, mirror dedup),
 * Pre-AGC & MCRA noise reduction, parallel multi-scale matching (2.35s/4.5s, 4-phase, 4-band EQ,
 * hot-bucket O(log K) recovery, GSCNV1 NPC context, WVT1/SPF1/BandEnvelopeNCC Police),
 * DualDomainTracker (Background radio/music + Foreground npc/police overlay),
 * and AdaptiveStepScheduler thermal/CPU throttling.
 */
class RecognitionSession {
public:
    static constexpr int kTargetRate = 11025;
    static constexpr size_t kFastWindowSamples = 25909; // 2.35s @ 11025 Hz
    static constexpr size_t kWindowSamples = kFastWindowSamples;
    static constexpr size_t kLongWindowSamples = 49613; // 4.50s @ 11025 Hz
    static constexpr size_t kWarmupSamples = 16538;     // 1.50s @ 11025 Hz

    RecognitionSession(
        std::vector<std::shared_ptr<FpIndex>> indices,
        int input_sample_rate,
        int channels = 1,
        std::vector<int> lib_roles = {});
    ~RecognitionSession();

    /** PS5 port: cap worker threads for sessions created afterwards (0 = auto). */
    static void set_worker_thread_override(int threads) noexcept;

    RecognitionSession(const RecognitionSession&) = delete;
    RecognitionSession& operator=(const RecognitionSession&) = delete;

    void configure(double silence_db, int min_votes, double margin, double mic_gain);
    void configure_advanced(int sensitivity_mode, int mic_policy);
    void reset();

    bool attach_police(
        const std::string& fp_index_path,
        const std::string& pack_dir,
        const std::vector<double>& durations,
        uint32_t police_lib_index,
        std::string& out_error);
    void set_police_enabled(bool enabled) noexcept;
    /** PS5 port: every second step only the police matcher runs (radio / music / NPC matching and the background
     *  line are left alone), so police gets steps twice as often as the rest for about half the CPU. */
    void set_police_interleave(bool on) noexcept { police_interleave_ = on; }
    /** PS5 port: at most this many nomination phases for police (4 costs twice what 2 does, for little more). */
    void set_police_phases(int phases) noexcept { police_phases_cap_ = phases < 1 ? 1 : phases; }

    bool attach_npc_conversations(const std::string& conv_bin_path, std::string& out_error);

    /** Called from audio capture thread (real-time safe, lock-free). */
    void push_pcm16(const int16_t* samples, size_t count);
    void push_float(const float* samples, size_t count);
    void push_interleaved_pcm16(const int16_t* samples, size_t frames);
    void push_interleaved_float(const float* samples, size_t frames);

    /** Called periodically (~450-500ms) from recognition worker thread. */
    StepSnapshot step(double now_sec);

    /** Build full structured native diagnostics text & drain pending native log lines. */
    std::string drain_debug_report();

private:
    class WorkerPool {
    public:
        explicit WorkerPool(int num_threads);
        ~WorkerPool();

        int thread_count() const noexcept { return static_cast<int>(threads_.size()); }
        void run_parallel(const std::vector<std::function<void(int worker_id)>>& tasks);

    private:
        std::vector<std::thread> threads_;
        std::mutex mu_;
        std::condition_variable cv_start_;
        std::condition_variable cv_done_;
        const std::vector<std::function<void(int)>>* current_tasks_ = nullptr;
        std::atomic<size_t> next_task_{0};
        size_t active_workers_ = 0;
        uint64_t generation_ = 0;
        bool stop_ = false;
    };

    struct WorkerContext {
        AudfprintExtractor extractor;
        MatcherWorkspace workspace;
        SpectralDenoiser denoiser;
        std::vector<float> clean_buf;
        std::vector<MatcherWorkspace::ScopedHit> scoped_votes;

        WorkerContext()
            : extractor(kLongWindowSamples + 1024),
              clean_buf(kLongWindowSamples + 1024, 0.0f) {}
    };

    MatchConfig match_cfg_{};
    TrackerConfig bg_tracker_cfg_{};
    TrackerConfig fg_tracker_cfg_{};
    SensitivityMode sensitivity_ = SensitivityMode::EXTREME;

    std::vector<std::shared_ptr<FpIndex>> indices_;
    std::vector<int> lib_roles_;
    int npc_lib_index_ = -1;

    MicArrayDsp mic_dsp_;
    BroadcastTracker bg_tracker_;
    BroadcastTracker fg_tracker_;
    PoliceMatcher police_matcher_;
    uint32_t police_lib_index_ = 0;
    std::atomic<bool> police_enabled_{false};
    bool police_interleave_ = false;
    int police_phases_cap_ = 4;
    uint64_t light_counter_ = 0;
    ConversationEngine conversation_;

    WorkerPool pool_;
    WorkerContext main_ctx_;
    std::vector<std::unique_ptr<WorkerContext>> worker_ctxs_;

    // Adaptive CPU/Thermal scheduler state
    uint64_t step_counter_ = 0;
    double last_step_sec_ = -1.0;
    double step_ema_ms_ = 0.0;
    int throttle_level_ = 0;
    int overload_streak_ = 0;
    int cool_streak_ = 0;
    int last_mirror_mask_ = -1;
    int last_dead_mask_ = -1;

    // Reusable per-step view buffers
    std::vector<AudioView> raw_views_;
    std::vector<std::vector<float>> agc_views_;
    StepSnapshot last_snap_{};

    // Thread-safe circular diagnostic log buffer
    std::mutex log_mu_;
    std::deque<std::string> log_ring_;
    void push_log(const std::string& line);

    double track_duration_of(uint32_t lib_idx, uint32_t track_n) const noexcept;
    void match_indices_split(
        WorkerContext& ctx,
        const float* pcm,
        size_t count,
        const ExtractOptions& opts,
        int num_phases,
        double now_sec,
        bool has_bg_exp, uint32_t exp_bg_lib, uint32_t exp_bg_track, double exp_bg_pos,
        bool has_fg_exp, uint32_t exp_fg_lib, uint32_t exp_fg_track, double exp_fg_pos,
        const MatchConfig& cfg,
        uint8_t match_stage_tag,
        EvidenceResult& out_bg,
        EvidenceResult& out_fg,
        bool run_npc_scoped,
        MatchResult& out_ctx_match,
        std::vector<uint32_t>& out_ctx_possible) const;
};

} // namespace gamesub
