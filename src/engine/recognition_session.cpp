#include "recognition_session.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdarg>
#include <cstdio>

#ifdef __ANDROID__
#include <android/log.h>
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "GameSubNative", __VA_ARGS__)
#else
#define LOGI(...) ((void)0)
#endif

namespace gamesub {

namespace {
struct Biquad {
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    double z1 = 0, z2 = 0;

    static Biquad highpass(double sr, double fc, double q = 0.70710678) {
        const double w0 = 2.0 * 3.14159265358979323846 * fc / sr;
        const double cw = std::cos(w0), sw = std::sin(w0);
        const double alpha = sw / (2.0 * q);
        const double a0 = 1.0 + alpha;
        return {(1.0 + cw) * 0.5 / a0, -(1.0 + cw) / a0, (1.0 + cw) * 0.5 / a0,
                (-2.0 * cw) / a0, (1.0 - alpha) / a0, 0.0, 0.0};
    }

    static Biquad lowpass(double sr, double fc, double q = 0.70710678) {
        const double w0 = 2.0 * 3.14159265358979323846 * fc / sr;
        const double cw = std::cos(w0), sw = std::sin(w0);
        const double alpha = sw / (2.0 * q);
        const double a0 = 1.0 + alpha;
        return {(1.0 - cw) * 0.5 / a0, (1.0 - cw) / a0, (1.0 - cw) * 0.5 / a0,
                (-2.0 * cw) / a0, (1.0 - alpha) / a0, 0.0, 0.0};
    }

    void process(float* buf, size_t n) noexcept {
        for (size_t i = 0; i < n; ++i) {
            const double x = static_cast<double>(buf[i]);
            const double y = b0 * x + z1;
            z1 = b1 * x - a1 * y + z2;
            z2 = b2 * x - a2 * y;
            buf[i] = static_cast<float>(y);
        }
    }
};

void suppress_impulses(float* buf, size_t n, float thresh_mult, float cap_mult) {
    constexpr size_t kFrame = 256;
    const size_t n_frames = n / kFrame;
    if (n_frames < 8) return;
    std::vector<float> rms_list(n_frames);
    for (size_t fi = 0; fi < n_frames; ++fi) {
        const float* p = &buf[fi * kFrame];
        float ss = 0.0f;
        for (size_t j = 0; j < kFrame; ++j) ss += p[j] * p[j];
        rms_list[fi] = std::sqrt(ss / static_cast<float>(kFrame));
    }
    std::vector<float> sorted_rms = rms_list;
    std::nth_element(sorted_rms.begin(), sorted_rms.begin() + n_frames / 2, sorted_rms.end());
    const float med = sorted_rms[n_frames / 2];
    if (med > 1e-4f) {
        const float thresh = med * thresh_mult;
        const float cap = med * cap_mult;
        for (size_t fi = 0; fi < n_frames; ++fi) {
            if (rms_list[fi] > thresh) {
                const float scale = cap / rms_list[fi];
                float* p = &buf[fi * kFrame];
                for (size_t j = 0; j < kFrame; ++j) p[j] *= scale;
            }
        }
    }
}

std::atomic<int> g_worker_override{0};

int pick_pool_size() {
    // PS5 port: allow the host to cap worker threads (the game owns most CPU cores).
    const int forced = g_worker_override.load(std::memory_order_relaxed);
    if (forced > 0) return forced;
    const unsigned int hw = std::thread::hardware_concurrency();
    if (hw >= 7) return 3;
    if (hw >= 4) return 2;
    return 1;
}

const char* stage_label(int st) noexcept {
    switch (st) {
        case 0: return "Fast2.35";
        case 1: return "Long4.5";
        case 2: return "EQ4Band";
        case 3: return "MCRA";
        case 4: return "DenseCont";
        case 5: return "CtxScoped";
        case 6: return "CtxPred";
        case 7: return "PoliceWvt1";
        case 8: return "PoliceHpf650";
        case 9: return "PoliceSpf1";
        case 10: return "PoliceEnvNcc";
        default: return "Unknown";
    }
}
} // namespace

RecognitionSession::WorkerPool::WorkerPool(int num_threads) {
    const int n = std::clamp(num_threads, 0, 4);
    for (int i = 0; i < n; ++i) {
        threads_.emplace_back([this, i]() {
            uint64_t seen_gen = 0;
            while (true) {
                const std::vector<std::function<void(int)>>* tasks = nullptr;
                {
                    std::unique_lock<std::mutex> lk(mu_);
                    cv_start_.wait(lk, [&]() { return stop_ || generation_ != seen_gen; });
                    if (stop_) return;
                    seen_gen = generation_;
                    tasks = current_tasks_;
                }
                if (tasks) {
                    while (true) {
                        const size_t idx = next_task_.fetch_add(1, std::memory_order_relaxed);
                        if (idx >= tasks->size()) break;
                        (*tasks)[idx](i);
                    }
                }
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    if (--active_workers_ == 0) {
                        cv_done_.notify_all();
                    }
                }
            }
        });
    }
}

RecognitionSession::WorkerPool::~WorkerPool() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        stop_ = true;
    }
    cv_start_.notify_all();
    for (auto& t : threads_) {
        if (t.joinable()) t.join();
    }
}

void RecognitionSession::WorkerPool::run_parallel(const std::vector<std::function<void(int worker_id)>>& tasks) {
    if (tasks.empty()) return;
    if (threads_.empty() || tasks.size() == 1) {
        for (const auto& fn : tasks) fn(-1);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        current_tasks_ = &tasks;
        next_task_.store(0, std::memory_order_relaxed);
        active_workers_ = threads_.size();
        ++generation_;
    }
    cv_start_.notify_all();

    // Calling thread pitches in too cleanly as worker_id = -1
    while (true) {
        const size_t idx = next_task_.fetch_add(1, std::memory_order_relaxed);
        if (idx >= tasks.size()) break;
        tasks[idx](-1);
    }

    std::unique_lock<std::mutex> lk(mu_);
    cv_done_.wait(lk, [&]() { return active_workers_ == 0; });
    current_tasks_ = nullptr;
}

void RecognitionSession::set_worker_thread_override(int threads) noexcept {
    g_worker_override.store(threads < 0 ? 0 : threads, std::memory_order_relaxed);
}

RecognitionSession::RecognitionSession(
    std::vector<std::shared_ptr<FpIndex>> indices,
    int input_sample_rate,
    int channels,
    std::vector<int> lib_roles)
    : indices_(std::move(indices)),
      lib_roles_(std::move(lib_roles)),
      mic_dsp_(input_sample_rate, channels),
      pool_(pick_pool_size()) {

    if (lib_roles_.size() != indices_.size()) {
        lib_roles_.resize(indices_.size());
        for (size_t i = 0; i < indices_.size(); ++i) {
            // Infer NPC library conservatively if caller used legacy constructor (> 10,000 tracks)
            const bool looks_npc = indices_[i] && indices_[i]->track_count() > 10000;
            lib_roles_[i] = static_cast<int>(looks_npc ? LibDomainRole::NPC : LibDomainRole::BACKGROUND);
        }
    }
    for (size_t i = 0; i < lib_roles_.size(); ++i) {
        if (lib_roles_[i] == static_cast<int>(LibDomainRole::NPC)) {
            npc_lib_index_ = static_cast<int>(i);
            break;
        }
    }

    bg_tracker_cfg_.coast = 12.0;
    bg_tracker_cfg_.track_memory = 14.0;
    bg_tracker_cfg_.confirm = 2;
    fg_tracker_cfg_.coast = 1.8;
    fg_tracker_cfg_.track_memory = 5.0;
    fg_tracker_cfg_.confirm = 2;
    bg_tracker_.set_config(bg_tracker_cfg_);
    fg_tracker_.set_config(fg_tracker_cfg_);

    const int n_pool = pool_.thread_count();
    worker_ctxs_.reserve(static_cast<size_t>(n_pool));
    for (int i = 0; i < n_pool; ++i) {
        worker_ctxs_.push_back(std::make_unique<WorkerContext>());
    }
    last_snap_.worker_threads = 1 + n_pool;
    last_snap_.physical_channels = channels;
}

RecognitionSession::~RecognitionSession() = default;

void RecognitionSession::push_log(const std::string& line) {
    std::lock_guard<std::mutex> lk(log_mu_);
    if (log_ring_.size() >= 250) {
        log_ring_.pop_front();
    }
    log_ring_.push_back(line);
}

void RecognitionSession::configure(double silence_db, int min_votes, double margin, double mic_gain) {
    bg_tracker_cfg_.silence_db = silence_db;
    fg_tracker_cfg_.silence_db = silence_db;
    bg_tracker_.set_config(bg_tracker_cfg_);
    fg_tracker_.set_config(fg_tracker_cfg_);
    match_cfg_.min_votes = std::max(3, min_votes);
    match_cfg_.margin = std::max(1.05, margin);
    mic_dsp_.set_mic_gain(mic_gain);
}

void RecognitionSession::configure_advanced(int sensitivity_mode, int mic_policy) {
    const auto new_sens = static_cast<SensitivityMode>(std::clamp(sensitivity_mode, 0, 2));
    if (new_sens != sensitivity_) {
        sensitivity_ = new_sens;
        char buf[96];
        std::snprintf(buf, sizeof(buf), "CFG sensitivity=%d", static_cast<int>(sensitivity_));
        push_log(buf);
    }
    mic_dsp_.set_policy(static_cast<MicPolicy>(std::clamp(mic_policy, 0, 3)));
}

void RecognitionSession::reset() {
    mic_dsp_.reset();
    bg_tracker_.reset();
    fg_tracker_.reset();
    conversation_.reset();
    main_ctx_.denoiser.reset();
    for (auto& wc : worker_ctxs_) wc->denoiser.reset();
    step_counter_ = 0;
    last_step_sec_ = -1.0;
    step_ema_ms_ = 0.0;
    throttle_level_ = 0;
    overload_streak_ = 0;
    cool_streak_ = 0;
    last_mirror_mask_ = -1;
    last_dead_mask_ = -1;
}

bool RecognitionSession::attach_police(
    const std::string& fp_index_path,
    const std::string& pack_dir,
    const std::vector<double>& durations,
    uint32_t police_lib_index,
    std::string& out_error) {
    police_lib_index_ = police_lib_index;
    const bool ok = police_matcher_.open(fp_index_path, pack_dir, durations, out_error);
    push_log(ok ? "INIT police_pack attached" : ("ERR police_pack: " + out_error));
    return ok;
}

void RecognitionSession::set_police_enabled(bool enabled) noexcept {
    police_enabled_.store(enabled, std::memory_order_relaxed);
}

bool RecognitionSession::attach_npc_conversations(const std::string& conv_bin_path, std::string& out_error) {
    const bool ok = conversation_.open(conv_bin_path, out_error);
    push_log(ok ? "INIT GSCNV1 conversations attached" : ("WARN GSCNV1: " + out_error));
    return ok;
}

void RecognitionSession::push_pcm16(const int16_t* samples, size_t count) {
    // Legacy mono path (kept for backwards compatibility with existing JNI/host callers)
    const size_t ch = static_cast<size_t>(std::max(1, mic_dsp_.channels()));
    mic_dsp_.push_interleaved_pcm16(samples, count / ch);
}

void RecognitionSession::push_float(const float* samples, size_t count) {
    const size_t ch = static_cast<size_t>(std::max(1, mic_dsp_.channels()));
    mic_dsp_.push_interleaved_float(samples, count / ch);
}

void RecognitionSession::push_interleaved_pcm16(const int16_t* samples, size_t frames) {
    mic_dsp_.push_interleaved_pcm16(samples, frames);
}

void RecognitionSession::push_interleaved_float(const float* samples, size_t frames) {
    mic_dsp_.push_interleaved_float(samples, frames);
}

double RecognitionSession::track_duration_of(uint32_t lib_idx, uint32_t track_n) const noexcept {
    if (track_n == 0) return 0.0;
    if (police_matcher_.is_open() && lib_idx == police_lib_index_) {
        return police_matcher_.track_duration(track_n);
    }
    if (lib_idx < indices_.size() && indices_[lib_idx]) {
        return indices_[lib_idx]->track_duration(track_n);
    }
    return 0.0;
}

void RecognitionSession::match_indices_split(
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
    std::vector<uint32_t>& out_ctx_possible) const {

    if (!ctx.workspace.extract_query_phases(ctx.extractor, pcm, count, opts, num_phases)) return;

    // Group matching in ONE shared pass over all open indices
    // Note: match_extracted operates on indices_, so run background indices & npc separately cleanly or per-index
    std::vector<std::shared_ptr<FpIndex>> single_idx(1);
    for (uint32_t lib = 0; lib < static_cast<uint32_t>(indices_.size()); ++lib) {
        if (!indices_[lib] || !indices_[lib]->is_open()) continue;
        single_idx[0] = indices_[lib];
        const bool is_npc = (lib_roles_[lib] == static_cast<int>(LibDomainRole::NPC));
        const uint32_t exp_t = is_npc ? (has_fg_exp && exp_fg_lib == lib ? exp_fg_track : 0u)
                                      : (has_bg_exp && exp_bg_lib == lib ? exp_bg_track : 0u);
        const double exp_p = is_npc ? exp_fg_pos : exp_bg_pos;
        const uint32_t exp_l = (exp_t > 0) ? 0u : 999u;

        EvidenceResult ev = ctx.workspace.match_extracted(
            single_idx, count, now_sec, exp_l, exp_t, exp_p, cfg);
        auto fix_lib = [&](MatchResult& mr) {
            if (mr.valid) {
                mr.lib_index = lib;
                mr.match_stage = match_stage_tag;
            }
        };
        fix_lib(ev.discovery);
        fix_lib(ev.continuation);

        EvidenceResult& dst = is_npc ? out_fg : out_bg;
        if (ev.discovery.valid && (!dst.discovery.valid || ev.discovery.rarity_score > dst.discovery.rarity_score)) {
            dst.discovery = ev.discovery;
        }
        if (ev.continuation.valid) {
            dst.continuation = ev.continuation;
        }
        if (ev.ambiguous) {
            dst.ambiguous = true;
        }
    }

    if (run_npc_scoped && !out_fg.discovery.valid && npc_lib_index_ >= 0 &&
        indices_[npc_lib_index_] && indices_[npc_lib_index_]->is_open() &&
        conversation_.has_live_scene(now_sec)) {
        const bool extreme = (sensitivity_ == SensitivityMode::EXTREME);
        const int scoped_min_votes = extreme ? 4 : 5;
        conversation_.match_scoped(
            *indices_[npc_lib_index_],
            ctx.workspace,
            count,
            now_sec,
            static_cast<uint32_t>(npc_lib_index_),
            cfg.fresh,
            scoped_min_votes,
            extreme,
            ctx.scoped_votes,
            out_ctx_match,
            out_ctx_possible);
    }
}

StepSnapshot RecognitionSession::step(double now_sec) {
    const auto t_start = std::chrono::steady_clock::now();

    mic_dsp_.process_pending();
    const MicArrayTelemetry mic_tel = mic_dsp_.telemetry();

    const int cur_mirror = static_cast<int>(mic_tel.mirror_channel_mask);
    const int cur_dead = static_cast<int>(mic_tel.dead_channel_mask);
    if (cur_mirror != last_mirror_mask_ || cur_dead != last_dead_mask_) {
        last_mirror_mask_ = cur_mirror;
        last_dead_mask_ = cur_dead;
        char msg[128];
        std::snprintf(msg, sizeof(msg), "MIC phys=%d eff=%d mirror=0x%x dead=0x%x primary=ch%d",
                      mic_tel.physical_channels, mic_tel.effective_channels,
                      cur_mirror, cur_dead, mic_tel.primary_channel);
        push_log(msg);
    }

    const size_t avail = mic_dsp_.available_samples();
    if (avail < kWarmupSamples) {
        StepSnapshot snap;
        snap.state = static_cast<int>(TrackerState::SEARCHING);
        snap.level_db = mic_tel.channel_dbfs[std::clamp(mic_tel.primary_channel, 0, 3)];
        snap.physical_channels = mic_tel.physical_channels;
        snap.effective_channels = mic_tel.effective_channels;
        snap.fake_stereo = mic_tel.fake_stereo_detected;
        snap.worker_threads = 1 + pool_.thread_count();
        last_snap_ = snap;
        return snap;
    }

    // Grab up to 4.5s views (Beam_GCC, Beam_Coh, Ch_best, Ch_alt)
    mic_dsp_.snapshot_views(kLongWindowSamples, raw_views_);
    if (raw_views_.empty()) return last_snap_;

    // Analyze true tail dB + voice-band SNR on primary & best raw view
    SpectralDenoiser::SignalStats sig_stats =
        SpectralDenoiser::analyze_signal(raw_views_[0].pcm_11k.data(), raw_views_[0].pcm_11k.size());
    for (size_t v = 1; v < raw_views_.size(); ++v) {
        const auto st = SpectralDenoiser::analyze_signal(raw_views_[v].pcm_11k.data(), raw_views_[v].pcm_11k.size());
        if (st.voice_snr_db > sig_stats.voice_snr_db) sig_stats.voice_snr_db = st.voice_snr_db;
        if (st.raw_tail_db > sig_stats.raw_tail_db) sig_stats.raw_tail_db = st.raw_tail_db;
    }

    const double raw_db = sig_stats.raw_tail_db;
    const bool extreme = (sensitivity_ == SensitivityMode::EXTREME);
    const bool balanced = (sensitivity_ == SensitivityMode::BALANCED);
    const bool high_snr_quiet_signal = (extreme || balanced) && (raw_db >= -68.0) && (sig_stats.voice_snr_db >= 5.5);
    const bool silent = (raw_db < bg_tracker_cfg_.silence_db) && !high_snr_quiet_signal;

    // Pre-AGC boost per view (keep STANDARD pure unboosted; BALANCED/EXTREME lift quiet captures safely)
    agc_views_.resize(raw_views_.size());
    for (size_t v = 0; v < raw_views_.size(); ++v) {
        agc_views_[v].resize(raw_views_[v].pcm_11k.size());
        if (sensitivity_ == SensitivityMode::STANDARD) {
            std::copy(raw_views_[v].pcm_11k.begin(), raw_views_[v].pcm_11k.end(), agc_views_[v].begin());
        } else {
            const auto vst = SpectralDenoiser::analyze_signal(raw_views_[v].pcm_11k.data(), raw_views_[v].pcm_11k.size());
            SpectralDenoiser::apply_soft_pre_agc(raw_views_[v].pcm_11k.data(), agc_views_[v].data(),
                                                   raw_views_[v].pcm_11k.size(), vst.raw_tail_db);
        }
    }

    uint32_t exp_bg_lib = 0, exp_bg_track = 0;
    double exp_bg_pos = 0.0;
    const bool has_bg_exp = bg_tracker_.has_expected(now_sec, exp_bg_lib, exp_bg_track, exp_bg_pos);

    uint32_t exp_fg_lib = 0, exp_fg_track = 0;
    double exp_fg_pos = 0.0;
    const bool has_fg_exp = fg_tracker_.has_expected(now_sec, exp_fg_lib, exp_fg_track, exp_fg_pos);

    EvidenceResult bg_ev, fg_ev;
    MatchResult pol_res;
    MatchResult ctx_res;
    std::vector<uint32_t> ctx_possible;
    int hit_view_idx = 0;
    std::string hit_view_name = raw_views_[0].name;

    bool light = false; // police-only step (set_police_interleave)
    if (!silent) {
        light = police_interleave_ && police_enabled_.load(std::memory_order_relaxed) && police_matcher_.is_open() &&
                (++light_counter_ & 1u) == 0;
        if (!light) ++step_counter_;

        MatchConfig eff_cfg = match_cfg_;
        if (extreme) {
            eff_cfg.num_phases = (throttle_level_ >= 2) ? 2 : 4;
            eff_cfg.soft_max_postings = 480;
            eff_cfg.fresh = std::max(match_cfg_.fresh, 0.90);
            eff_cfg.allow_low_vote_rescue = true;
            eff_cfg.low_vote_rarity_min = 9.5;
        } else if (balanced) {
            eff_cfg.num_phases = (throttle_level_ >= 2) ? 2 : 4;
            eff_cfg.soft_max_postings = 360;
            eff_cfg.fresh = std::max(match_cfg_.fresh, 0.78);
            eff_cfg.allow_low_vote_rescue = false;
        } else {
            eff_cfg.num_phases = 2;
            eff_cfg.soft_max_postings = 0;
            eff_cfg.allow_low_vote_rescue = false;
        }

        PoliceConfig pol_cfg;
        pol_cfg.extreme_mode = extreme || balanced;
        pol_cfg.nomin_min_votes = 5u;
        pol_cfg.nomin_fresh_sec = extreme ? 0.90 : 0.75;
        pol_cfg.nomin_max_candidates = extreme ? 8u : 6u;
        pol_cfg.num_phases = std::min(police_phases_cap_, (throttle_level_ >= 1) ? 2 : eff_cfg.num_phases);
        police_matcher_.set_config(pol_cfg);

        // Slice helper for latest 2.35s tail of view v
        auto tail_235 = [&](size_t v, const float*& out_ptr, size_t& out_len) {
            const auto& buf = agc_views_[v];
            out_len = std::min(buf.size(), kFastWindowSamples);
            out_ptr = buf.data() + (buf.size() - out_len);
        };

        auto get_ctx = [&](int worker_id) -> WorkerContext& {
            return (worker_id >= 0 && worker_id < static_cast<int>(worker_ctxs_.size()))
                ? *worker_ctxs_[worker_id]
                : main_ctx_;
        };

        // ---- Stage 0: Primary View0 (2.35s) + PoliceMatcher in parallel ----
        const bool run_pol = police_enabled_.load(std::memory_order_relaxed) && police_matcher_.is_open();
        int pol_hit_view = 0;
        std::vector<std::function<void(int)>> stage0_tasks;

        if (!light) stage0_tasks.push_back([&](int wid) {
            WorkerContext& wctx = get_ctx(wid);
            const float* q_ptr = nullptr;
            size_t q_len = 0;
            tail_235(0, q_ptr, q_len);
            if (wctx.clean_buf.size() < q_len) wctx.clean_buf.resize(q_len);
            std::memcpy(wctx.clean_buf.data(), q_ptr, q_len * sizeof(float));
            suppress_impulses(wctx.clean_buf.data(), q_len, 3.5f, 3.0f);

            ExtractOptions opts;
            opts.density = AudfprintExtractor::kDensity;
            match_indices_split(
                wctx, wctx.clean_buf.data(), q_len, opts, eff_cfg.num_phases, now_sec,
                has_bg_exp, exp_bg_lib, exp_bg_track, exp_bg_pos,
                has_fg_exp, exp_fg_lib, exp_fg_track, exp_fg_pos,
                eff_cfg, 0, bg_ev, fg_ev,
                true, ctx_res, ctx_possible);
        });

        if (run_pol) {
            stage0_tasks.push_back([&](int wid) {
                WorkerContext& wctx = get_ctx(wid);
                const float* q_ptr = nullptr;
                size_t q_len = 0;
                tail_235(0, q_ptr, q_len);
                pol_res = police_matcher_.match_window(
                    wctx.workspace, wctx.extractor, q_ptr, q_len, now_sec, police_lib_index_);
                // If Beam missed Police in Extreme mode with multiple mics, retry best raw physical mic
                if (!pol_res.valid && extreme && throttle_level_ < 2 && agc_views_.size() >= 3) {
                    const float* alt_ptr = nullptr;
                    size_t alt_len = 0;
                    tail_235(2, alt_ptr, alt_len);
                    MatchResult alt_pol = police_matcher_.match_window(
                        wctx.workspace, wctx.extractor, alt_ptr, alt_len, now_sec, police_lib_index_);
                    if (alt_pol.valid) {
                        pol_res = alt_pol;
                        pol_hit_view = 2;
                    }
                }
            });
        }

        if (sensitivity_ == SensitivityMode::STANDARD || stage0_tasks.size() == 1) {
            for (auto& fn : stage0_tasks) fn(-1);
        } else {
            pool_.run_parallel(stage0_tasks);
        }

        if (ctx_res.valid && !fg_ev.discovery.valid) {
            fg_ev.discovery = ctx_res;
        }
        if (pol_res.valid) {
            pol_res.matched_hashes = std::max<uint32_t>(12u, pol_res.matched_hashes);
            pol_res.runner_up = 0;
            fg_ev.discovery = pol_res;
            hit_view_idx = pol_hit_view;
        }

        // ---- Stage 1 & Stage 2 Rescue (when discovery/cont missed OR active NPC dialogue lacks fg hit) ----
        const bool need_bg_discovery = !bg_ev.discovery.valid && !bg_ev.continuation.valid;
        const bool need_fg_rescue = (has_fg_exp || conversation_.has_live_scene(now_sec)) &&
                                    !fg_ev.discovery.valid && !fg_ev.continuation.valid;
        const bool need_heavy_rescue = (sensitivity_ != SensitivityMode::STANDARD) &&
                                       ((need_bg_discovery && !fg_ev.discovery.valid && !fg_ev.continuation.valid) ||
                                        need_fg_rescue);

        if (need_heavy_rescue && !light) {
            struct RescueResult {
                EvidenceResult bg;
                EvidenceResult fg;
                MatchResult ctx;
                std::vector<uint32_t> ctx_pos;
                int view_idx = 0;
            };
            std::vector<std::function<void(int)>> rescue_tasks;
            std::vector<RescueResult> results(4);
            std::atomic<int> slot_idx{0};

            // Pass A: 4-Band Equalized + MCRA denoised on View 0 (2.35s)
            rescue_tasks.push_back([&](int wid) {
                const int slot = slot_idx.fetch_add(1, std::memory_order_relaxed);
                WorkerContext& wctx = get_ctx(wid);
                const float* q_ptr = nullptr;
                size_t q_len = 0;
                tail_235(0, q_ptr, q_len);
                ExtractOptions opts;
                opts.density = 110.0;
                opts.max_pks_per_frame = 6;
                opts.stratified_eq = true;
                opts.denoise_mcra = true;
                opts.denoiser = &wctx.denoiser;
                match_indices_split(
                    wctx, q_ptr, q_len, opts, 2, now_sec,
                    has_bg_exp, exp_bg_lib, exp_bg_track, exp_bg_pos,
                    has_fg_exp, exp_fg_lib, exp_fg_track, exp_fg_pos,
                    eff_cfg, 2, results[slot].bg, results[slot].fg,
                    false, results[slot].ctx, results[slot].ctx_pos);
                results[slot].view_idx = 0;
            });

            // Pass B: Secondary View (Beam_Coh or best independent physical channel) with 200Hz HPF
            if (agc_views_.size() >= 2 && throttle_level_ < 2) {
                const size_t sec_view = (agc_views_.size() >= 3 && std::strcmp(raw_views_[1].name, "Beam_Coh") == 0) ? 1 : (agc_views_.size() - 1);
                rescue_tasks.push_back([&, sec_view](int wid) {
                    const int slot = slot_idx.fetch_add(1, std::memory_order_relaxed);
                    WorkerContext& wctx = get_ctx(wid);
                    const float* q_ptr = nullptr;
                    size_t q_len = 0;
                    tail_235(sec_view, q_ptr, q_len);
                    if (wctx.clean_buf.size() < q_len) wctx.clean_buf.resize(q_len);
                    std::memcpy(wctx.clean_buf.data(), q_ptr, q_len * sizeof(float));
                    Biquad::highpass(kTargetRate, 200.0).process(wctx.clean_buf.data(), q_len);
                    suppress_impulses(wctx.clean_buf.data(), q_len, 2.8f, 2.5f);

                    ExtractOptions opts;
                    opts.density = 120.0;
                    match_indices_split(
                        wctx, wctx.clean_buf.data(), q_len, opts, 2, now_sec,
                        has_bg_exp, exp_bg_lib, exp_bg_track, exp_bg_pos,
                        has_fg_exp, exp_fg_lib, exp_fg_track, exp_fg_pos,
                        eff_cfg, 2, results[slot].bg, results[slot].fg,
                        false, results[slot].ctx, results[slot].ctx_pos);
                    results[slot].view_idx = static_cast<int>(sec_view);
                });
            }

            // Pass C: 4.5s Cross-Explosion Long Window + MCRA Wiener (Extreme mode + budget OK)
            const bool allow_long = extreme && (agc_views_[0].size() >= static_cast<size_t>(kTargetRate * 3.1)) &&
                                    (throttle_level_ == 0 || (throttle_level_ == 1 && (step_counter_ % 2 == 0)));
            if (allow_long) {
                rescue_tasks.push_back([&](int wid) {
                    const int slot = slot_idx.fetch_add(1, std::memory_order_relaxed);
                    WorkerContext& wctx = get_ctx(wid);
                    const auto& buf = agc_views_[0];
                    ExtractOptions opts;
                    opts.density = 85.0;
                    opts.denoise_mcra = true;
                    opts.denoiser = &wctx.denoiser;
                    opts.update_denoiser_state = false;
                    match_indices_split(
                        wctx, buf.data(), buf.size(), opts, 2, now_sec,
                        has_bg_exp, exp_bg_lib, exp_bg_track, exp_bg_pos,
                        has_fg_exp, exp_fg_lib, exp_fg_track, exp_fg_pos,
                        eff_cfg, 1, results[slot].bg, results[slot].fg,
                        true, results[slot].ctx, results[slot].ctx_pos);
                    results[slot].view_idx = 0;
                });
            }

            // Pass D: Combined whitening + Speech bandpass backup (when throttle == 0)
            if (throttle_level_ == 0) {
                rescue_tasks.push_back([&](int wid) {
                    const int slot = slot_idx.fetch_add(1, std::memory_order_relaxed);
                    WorkerContext& wctx = get_ctx(wid);
                    const float* q_ptr = nullptr;
                    size_t q_len = 0;
                    tail_235(0, q_ptr, q_len);
                    ExtractOptions opts;
                    opts.density = 120.0;
                    opts.temporal_whitening = true;
                    opts.denoise_mcra = true;
                    opts.denoiser = &wctx.denoiser;
                    opts.update_denoiser_state = false;
                    match_indices_split(
                        wctx, q_ptr, q_len, opts, 2, now_sec,
                        has_bg_exp, exp_bg_lib, exp_bg_track, exp_bg_pos,
                        has_fg_exp, exp_fg_lib, exp_fg_track, exp_fg_pos,
                        eff_cfg, 3, results[slot].bg, results[slot].fg,
                        false, results[slot].ctx, results[slot].ctx_pos);
                    results[slot].view_idx = 0;
                });
            }

            pool_.run_parallel(rescue_tasks);

            const int used_slots = slot_idx.load(std::memory_order_relaxed);
            for (int i = 0; i < used_slots; ++i) {
                const auto& r = results[i];
                if (r.fg.discovery.valid && (!fg_ev.discovery.valid || r.fg.discovery.rarity_score > fg_ev.discovery.rarity_score)) {
                    fg_ev.discovery = r.fg.discovery;
                    hit_view_idx = r.view_idx;
                }
                if (r.fg.continuation.valid && !fg_ev.continuation.valid) {
                    fg_ev.continuation = r.fg.continuation;
                }
                if (r.ctx.valid && !fg_ev.discovery.valid) {
                    fg_ev.discovery = r.ctx;
                    ctx_possible = r.ctx_pos;
                    hit_view_idx = r.view_idx;
                }
                if (r.bg.discovery.valid && (!bg_ev.discovery.valid || r.bg.discovery.rarity_score > bg_ev.discovery.rarity_score)) {
                    bg_ev.discovery = r.bg.discovery;
                    hit_view_idx = r.view_idx;
                }
                if (r.bg.continuation.valid && !bg_ev.continuation.valid) {
                    bg_ev.continuation = r.bg.continuation;
                }
            }
        }

        // Dense Masked Continuation Recovery (if locked on bg & normal passes missed it)
        if (!light && has_bg_exp && !bg_ev.continuation.valid && !bg_ev.discovery.valid &&
            exp_bg_lib < indices_.size() && indices_[exp_bg_lib]) {
            const float* q_ptr = nullptr;
            size_t q_len = 0;
            tail_235(0, q_ptr, q_len);
            ExtractOptions opts;
            opts.density = 180.0;
            opts.max_pks_per_frame = 10;
            if (main_ctx_.workspace.extract_query_phases(main_ctx_.extractor, q_ptr, q_len, opts, 2)) {
                bg_ev.continuation = main_ctx_.workspace.verify_expected_continuation(
                    exp_bg_lib, *indices_[exp_bg_lib], q_len, now_sec,
                    exp_bg_track, exp_bg_pos, eff_cfg);
            }
        }

        // Conversation consensus prediction bridge when NPC next slot is text-identical
        if (!light && !fg_ev.discovery.valid && !fg_ev.continuation.valid && npc_lib_index_ >= 0 &&
            conversation_.has_live_scene(now_sec)) {
            const float* q_ptr = nullptr;
            size_t q_len = 0;
            tail_235(0, q_ptr, q_len);
            MatchResult pred;
            if (conversation_.try_predict(
                    q_ptr, q_len, now_sec, bg_tracker_cfg_.silence_db,
                    sig_stats.voice_snr_db, bg_tracker_cfg_.interval,
                    static_cast<uint32_t>(npc_lib_index_), extreme, pred)) {
                fg_ev.discovery = pred;
            }
        }
    } else {
        conversation_.notify_silence(now_sec);
    }

    // Update GSCNV1 state whenever foreground NPC hits
    if (fg_ev.discovery.valid && npc_lib_index_ >= 0 &&
        fg_ev.discovery.lib_index == static_cast<uint32_t>(npc_lib_index_) &&
        fg_ev.discovery.match_stage != 6) {
        if (!ctx_possible.empty()) {
            conversation_.observe_match(fg_ev.discovery, fg_tracker_cfg_.jump, &ctx_possible);
        } else {
            conversation_.observe_match(fg_ev.discovery, fg_tracker_cfg_.jump, nullptr);
        }
    }

    // Dual-Domain State Machines
    const uint32_t bg_dur_lib = bg_ev.discovery.valid ? bg_ev.discovery.lib_index : bg_ev.continuation.lib_index;
    const uint32_t bg_dur_t = bg_ev.discovery.valid ? bg_ev.discovery.track_n : bg_ev.continuation.track_n;
    // a police-only step knows nothing about the background line, and about the foreground only when police hit
    const Timeline& bg_line =
        light ? bg_tracker_.current() : bg_tracker_.update(bg_ev, now_sec, silent, track_duration_of(bg_dur_lib, bg_dur_t));

    const uint32_t fg_dur_lib = fg_ev.discovery.valid ? fg_ev.discovery.lib_index : fg_ev.continuation.lib_index;
    const uint32_t fg_dur_t = fg_ev.discovery.valid ? fg_ev.discovery.track_n : fg_ev.continuation.track_n;
    const Timeline& fg_line = light && !fg_ev.discovery.valid
                                  ? fg_tracker_.current()
                                  : fg_tracker_.update(fg_ev, now_sec, silent, track_duration_of(fg_dur_lib, fg_dur_t));

    // Active display domain: Foreground (NPC/Police) takes display priority whenever LOCKED
    const bool use_fg = (fg_line.state == TrackerState::LOCKED) ||
                        (bg_line.state != TrackerState::LOCKED && fg_line.state != TrackerState::SEARCHING);
    const Timeline& active = use_fg ? fg_line : bg_line;

    if (hit_view_idx >= 0 && hit_view_idx < static_cast<int>(raw_views_.size())) {
        hit_view_name = raw_views_[hit_view_idx].name;
    }

    const auto t_end = std::chrono::steady_clock::now();
    const double elapsed_ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();

    // Update AdaptiveStepScheduler
    const double interval_ms = (last_step_sec_ > 0.0)
        ? std::clamp((now_sec - last_step_sec_) * 1000.0, 200.0, 1200.0)
        : 480.0;
    last_step_sec_ = now_sec;
    step_ema_ms_ = (step_counter_ <= 1) ? elapsed_ms : (0.75 * step_ema_ms_ + 0.25 * elapsed_ms);
    if (!silent) {
        if (step_ema_ms_ > 0.72 * interval_ms) {
            ++overload_streak_;
            cool_streak_ = 0;
            if (overload_streak_ >= 2 && throttle_level_ < 2) {
                ++throttle_level_;
                overload_streak_ = 0;
                char msg[96];
                std::snprintf(msg, sizeof(msg), "WARN THROTTLE up -> L%d (ema=%.1fms / int=%.0fms)",
                              throttle_level_, step_ema_ms_, interval_ms);
                push_log(msg);
            }
        } else if (step_ema_ms_ < 0.48 * interval_ms) {
            ++cool_streak_;
            overload_streak_ = 0;
            if (cool_streak_ >= 6 && throttle_level_ > 0) {
                --throttle_level_;
                cool_streak_ = 0;
                char msg[96];
                std::snprintf(msg, sizeof(msg), "INFO THROTTLE down -> L%d (ema=%.1fms)", throttle_level_, step_ema_ms_);
                push_log(msg);
            }
        } else {
            overload_streak_ = 0;
            cool_streak_ = 0;
        }
    }

    const ConversationTelemetry ctx_tel = conversation_.telemetry(now_sec);

    if (active.state == TrackerState::LOCKED && active.match.valid &&
        (active.revision != last_snap_.revision || active.track_n != last_snap_.track_n ||
         static_cast<int>(active.state) != last_snap_.state)) {
        char msg[192];
        std::snprintf(msg, sizeof(msg),
                      "LOCKED dom=%s lib=%u trk=%u pos=%.2fs v=%u rar=%.1f via=%s(%s) ms=%.1f",
                      use_fg ? "FG" : "BG", active.lib_index, active.track_n, active.pos,
                      active.match.matched_hashes, active.match.rarity_score,
                      stage_label(active.match.match_stage), hit_view_name.c_str(), elapsed_ms);
        push_log(msg);
    }

    LOGI("step views=%zu db=%.1f snr=%.1f thr=%d active=%s st=%d lib=%u trk=%u pos=%.2f stage=%s ms=%.1f",
         raw_views_.size(), raw_db, sig_stats.voice_snr_db, throttle_level_,
         use_fg ? "FG" : "BG", static_cast<int>(active.state),
         active.lib_index, active.track_n, active.pos,
         stage_label(active.match.match_stage), elapsed_ms);

    StepSnapshot snap;
    snap.state = static_cast<int>(active.state);
    snap.lib_index = active.lib_index;
    snap.track_n = active.track_n;
    snap.pos_sec = active.pos;
    snap.confidence = active.match.confidence;
    snap.votes = static_cast<int>(active.match.matched_hashes);
    snap.level_db = raw_db;
    snap.match_ms = elapsed_ms;
    snap.revision = active.revision;
    snap.active_domain = use_fg ? 1 : 0;
    snap.match_stage = active.match.match_stage;
    snap.hit_view_id = hit_view_idx;
    snap.hit_view_name = hit_view_name;
    snap.effective_channels = mic_tel.effective_channels;
    snap.physical_channels = mic_tel.physical_channels;
    snap.fake_stereo = mic_tel.fake_stereo_detected;
    snap.tau_samples = mic_tel.estimated_tau_samples;
    snap.tau_ms = mic_tel.estimated_tau_ms;
    snap.coherence = mic_tel.mean_coherence;
    snap.voice_snr_db = sig_stats.voice_snr_db;
    snap.step_ema_ms = step_ema_ms_;
    snap.throttle_level = throttle_level_;
    snap.worker_threads = 1 + pool_.thread_count();
    snap.ctx_active = ctx_tel.active;
    snap.ctx_slot = ctx_tel.active_slot;
    snap.ctx_total_slots = ctx_tel.active_total_slots;
    snap.ctx_topic = ctx_tel.active_topic;
    snap.bg_state = static_cast<int>(bg_line.state);
    snap.bg_lib_index = bg_line.lib_index;
    snap.bg_track_n = bg_line.track_n;
    snap.bg_pos_sec = bg_line.pos;
    last_snap_ = snap;
    return snap;
}

namespace {
// snprintf-based append: keeps libc++ iostreams/locale (and their libc imports) out of the PS5 build.
void appendf(std::string& out, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void appendf(std::string& out, const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n > 0) out.append(buf, static_cast<size_t>(n) < sizeof buf ? static_cast<size_t>(n) : sizeof buf - 1);
}
} // namespace

std::string RecognitionSession::drain_debug_report() {
    const MicArrayTelemetry mic_tel = mic_dsp_.telemetry();
    std::string out;
    out.reserve(1024);
    out += "=== Native Engine Diagnostics ===\n";
    appendf(out, "Sensitivity=%d Workers=%d Throttle=L%d EMA=%dms LastStep=%dms\n", static_cast<int>(sensitivity_),
            static_cast<int>(1 + pool_.thread_count()), throttle_level_, static_cast<int>(std::llround(step_ema_ms_)),
            static_cast<int>(std::llround(last_snap_.match_ms)));
    appendf(out, "MicArray: phys=%d eff=%d primary=Ch%d mirror=0x%x dead=0x%x ringFill=%d%%\n",
            mic_tel.physical_channels, mic_tel.effective_channels, mic_tel.primary_channel,
            mic_tel.mirror_channel_mask, mic_tel.dead_channel_mask, static_cast<int>(mic_tel.ring_fill_ratio * 100.0));
    appendf(out, "GCC-PHAT: tau=%gsmp (%gms) meanCoh=%g voiceSNR=%gdB\n", mic_tel.estimated_tau_samples,
            mic_tel.estimated_tau_ms, mic_tel.mean_coherence, last_snap_.voice_snr_db);
    for (int c = 0; c < mic_tel.physical_channels && c < 4; ++c)
        appendf(out, "  Ch%d: dBFS=%g SNR=%gdB\n", c, mic_tel.channel_dbfs[static_cast<size_t>(c)],
                mic_tel.channel_snr_db[static_cast<size_t>(c)]);
    appendf(out, "Domain: active=%s state=%d lib=%u trk=%u pos=%gs view=%s stage=%s\n",
            last_snap_.active_domain == 1 ? "FG" : "BG", last_snap_.state, static_cast<unsigned>(last_snap_.lib_index),
            static_cast<unsigned>(last_snap_.track_n), last_snap_.pos_sec, last_snap_.hit_view_name.c_str(),
            stage_label(last_snap_.match_stage));
    appendf(out, "BG Holder: state=%d lib=%u trk=%u pos=%gs\n", last_snap_.bg_state,
            static_cast<unsigned>(last_snap_.bg_lib_index), static_cast<unsigned>(last_snap_.bg_track_n),
            last_snap_.bg_pos_sec);
    if (last_snap_.ctx_active)
        appendf(out, "NPC Context: topic=%s slot=%d/%d\n", last_snap_.ctx_topic.c_str(), last_snap_.ctx_slot,
                last_snap_.ctx_total_slots);
    out += "---LOG_START---\n";
    {
        std::lock_guard<std::mutex> lk(log_mu_);
        while (!log_ring_.empty()) {
            out += log_ring_.front();
            out += '\n';
            log_ring_.pop_front();
        }
    }
    return out;
}

} // namespace gamesub
