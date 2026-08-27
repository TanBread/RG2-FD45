/**
BSD 3-Clause License

This file is part of the Basalt project.
https://gitlab.com/VladyslavUsenko/basalt.git

Copyright (c) 2019, Vladyslav Usenko and Nikolaus Demmel.
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

* Redistributions of source code must retain the above copyright notice, this
  list of conditions and the following disclaimer.

* Redistributions in binary form must reproduce the above copyright notice,
  this list of conditions and the following disclaimer in the documentation
  and/or other materials provided with the distribution.

* Neither the name of the copyright holder nor the names of its
  contributors may be used to endorse or promote products derived from
  this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/

#pragma once

#include <memory>

#include <sophus/se2.hpp>
#include "basalt/imu/imu_types.h"
#include "basalt/imu/preintegration.h"
#include "basalt/utils/common_types.h"
#include "basalt/utils/imu_types.h"
#include "sophus/se3.hpp"

#include <tbb/blocked_range.h>
#include <tbb/concurrent_unordered_map.h>
#include <tbb/parallel_for.h>

#include <basalt/optical_flow/optical_flow.h>
#include <basalt/optical_flow/patch.h>

#include <basalt/utils/keypoints.h>
#include <basalt/vi_estimator/landmark_database.h>

#include <chrono>
#include <cstdlib>
#include <iostream>

namespace basalt {

/// Unlike PatchOpticalFlow, FrameToFrameOpticalFlow always tracks patches
/// against the previous frame, not the initial frame where a track was created.
/// While it might cause more drift of the patch location, it leads to longer
/// tracks in practice.
template <typename Scalar, template <typename> typename Pattern>
class FrameToFrameOpticalFlow final : public OpticalFlowTyped<Scalar, Pattern> {
 public:
  using Vector3d = Eigen::Matrix<double, 3, 1>;

  using typename OpticalFlowTyped<Scalar, Pattern>::PatchT;
  using typename OpticalFlowTyped<Scalar, Pattern>::Vector2;
  using typename OpticalFlowTyped<Scalar, Pattern>::Matrix2;
  using typename OpticalFlowTyped<Scalar, Pattern>::Vector3;
  using typename OpticalFlowTyped<Scalar, Pattern>::Matrix3;
  using typename OpticalFlowTyped<Scalar, Pattern>::Vector4;
  using typename OpticalFlowTyped<Scalar, Pattern>::Matrix4;
  using typename OpticalFlowTyped<Scalar, Pattern>::SE2;
  using typename OpticalFlowTyped<Scalar, Pattern>::SE3;
  using OpticalFlowTyped<Scalar, Pattern>::getNumCams;
  using OpticalFlowTyped<Scalar, Pattern>::calib;
  using OpticalFlowTyped<Scalar, Pattern>::E;

  using OpticalFlowBase::config;
  using OpticalFlowBase::depth_guess;
  using OpticalFlowBase::first_state_arrived;
  using OpticalFlowBase::frame_counter;
  using OpticalFlowBase::input_depth_queue;
  using OpticalFlowBase::input_img_queue;
  using OpticalFlowBase::input_imu_queue;
  using OpticalFlowBase::input_lm_bundle_queue;
  using OpticalFlowBase::input_state_queue;
  using OpticalFlowBase::last_keypoint_id;
  using OpticalFlowBase::latest_lm_bundle;
  using OpticalFlowBase::latest_state;
  using OpticalFlowBase::old_pyramid;
  using OpticalFlowBase::output_nonblock;
  using OpticalFlowBase::output_queue;
  using OpticalFlowBase::output_results_dropped;
  using OpticalFlowBase::patch_coord;
  using OpticalFlowBase::predicted_state;
  using OpticalFlowBase::processing_thread;
  using OpticalFlowBase::pyramid;
  using OpticalFlowBase::show_gui;
  using OpticalFlowBase::t_ns;
  using OpticalFlowBase::transforms;

  FrameToFrameOpticalFlow(const VioConfig& conf, const Calibration<double>& cal)
      : OpticalFlowTyped<Scalar, Pattern>(conf, cal),
        accel_cov(cal.dicrete_time_accel_noise_std().array().square()),
        gyro_cov(cal.dicrete_time_gyro_noise_std().array().square()),
        c(config.optical_flow_detection_grid_size),
        w(cal.resolution.at(0).x()),
        h(cal.resolution.at(0).y()),
        x_start((w % c) / 2),
        x_stop(x_start + c * (w / c - 1)),
        y_start((h % c) / 2),
        y_stop(y_start + c * (h / c - 1)) {
    latest_state = std::make_shared<PoseVelBiasState<double>>();
    predicted_state = std::make_shared<PoseVelBiasState<double>>();
    if (config.optical_flow_recall_enable) patches.reserve(3000);
    cells.resize(getNumCams());
    recalls.resize(getNumCams());
    for (size_t i = 0; i < getNumCams(); i++) cells.at(i).setZero(h / c + 1, w / c + 1);
  }

  void processingLoop() override {
    using std::make_shared;
    OpticalFlowInput::Ptr img;

    // Env-gated (VIT_COLLAPSE_LOG): the SLAM collapse is not in any compute stage
    // (processFrame ~10ms, VIO opt/marg ~2ms) -- it is in the loop's WAITS. Time the
    // input-image pop wait and processImu (which blocks popping IMU up to the image
    // timestamp -- suspected culprit during the ~600ms/frame collapse).
    static const bool loop_log = std::getenv("VIT_COLLAPSE_LOG") != nullptr;
    while (true) {
      std::chrono::steady_clock::time_point lt_pop0, lt_pop1, lt_imu0, lt_imu1;
      if (loop_log) lt_pop0 = std::chrono::steady_clock::now();
      input_img_queue.pop(img);
      if (loop_log) lt_pop1 = lt_imu0 = lt_imu1 = std::chrono::steady_clock::now();

      if (img == nullptr) {
        if (output_queue) output_queue->push(nullptr);
        break;
      }
      img->addTime("frontend_frames_received");

      while (input_depth_queue.try_pop(depth_guess)) continue;
      if (show_gui) img->depth_guess = depth_guess;

      while (input_lm_bundle_queue.try_pop(latest_lm_bundle)) continue;

      if (!input_state_queue.empty()) {
        while (input_state_queue.try_pop(latest_state)) continue;  // Flush
        first_state_arrived = true;
      } else if (first_state_arrived) {
        latest_state = make_shared<PoseVelBiasState<double>>(*predicted_state);
      }

      if (loop_log) lt_imu0 = std::chrono::steady_clock::now();
      if (first_state_arrived) {
        auto pim = processImu(img->t_ns);
        pim.predictState(*latest_state, constants::g, *predicted_state);
      }
      if (loop_log) lt_imu1 = std::chrono::steady_clock::now();
      img->addTime("frontend_preintegration_computed");

      processFrame(img->t_ns, img);

      if (loop_log) {
        double pop_ms = std::chrono::duration<double, std::milli>(lt_pop1 - lt_pop0).count();
        double imu_ms = std::chrono::duration<double, std::milli>(lt_imu1 - lt_imu0).count();
        std::cout << "vit_loop pop_ms=" << pop_ms << " imu_ms=" << imu_ms << std::endl;
      }
    }
  }

  IntegratedImuMeasurement<double> processImu(int64_t curr_t_ns) {
    int64_t prev_t_ns = t_ns;
    Vector3d bg = latest_state->bias_gyro;
    Vector3d ba = latest_state->bias_accel;
    IntegratedImuMeasurement<double> pim{prev_t_ns, bg, ba};

    if (input_imu_queue.empty()) return pim;

    // BASALT_IMU_NONBLOCK_CATCHUP=1: do not block waiting for the IMU stream to catch up to the
    // image timestamp. The blocking pop below stalls ~600 ms per frame during the SLAM pose-rate
    // collapse (docs/39, T192-T195): once frames are dropped, each processed image is ~600 ms ahead
    // of the arriving IMU, so this catch-up loop blocks for real-time IMU -- a self-sustaining stall.
    // Non-blocking integrates whatever is buffered and extends the last sample to curr_t_ns (the
    // "pretend last IMU happened now" step below), trading a little prediction accuracy for no stall.
    // Default ON since 2026-08-17: validated over a >15 min turntable soak with zero collapse
    // (docs/39 "Validation -- PASSED"), and a strict no-op on the healthy path (try_pop == the old
    // blocking pop whenever the 250 Hz IMU is ahead of the image time, which is always except during
    // the pathological empty-queue collapse). Set BASALT_IMU_NONBLOCK_CATCHUP=0 to restore the old
    // blocking behaviour (e.g. for a drift A/B).
    static const bool nonblock = [] {
      const char* e = std::getenv("BASALT_IMU_NONBLOCK_CATCHUP");
      return e == nullptr || (e[0] != '0' && e[0] != 'f' && e[0] != 'F');
    }();

    auto pop_imu = [&](ImuData<double>::Ptr& data) -> bool {
      ImuData<double>::Ptr sample;
      if (nonblock) {
        if (!input_imu_queue.try_pop(sample)) return false;  // queue empty: stop, do not block
      } else {
        input_imu_queue.pop(sample);  // Blocking pop (original behaviour)
      }
      if (sample == nullptr) return false;

      // Calibrate sample
      int64_t t = sample->t_ns;
      Vector3 a = calib.calib_accel_bias.getCalibrated(sample->accel.cast<Scalar>());
      Vector3 g = calib.calib_gyro_bias.getCalibrated(sample->gyro.cast<Scalar>());

      data = std::make_shared<ImuData<double>>();
      data->t_ns = t;
      data->accel = a.template cast<double>();
      data->gyro = g.template cast<double>();
      return true;
    };

    typename ImuData<double>::Ptr data = nullptr;
    if (!pop_imu(data)) return pim;

    while (data->t_ns <= prev_t_ns) {
      if (!pop_imu(data)) return pim;
    }

    while (data->t_ns <= curr_t_ns) {
      pim.integrate(*data, accel_cov, gyro_cov);
      if (!pop_imu(data)) break;  // no more IMU (queue empty when non-blocking, or shutdown): extend below
    }

    // Pretend last IMU sample before "now" happened now
    if (pim.get_start_t_ns() + pim.get_dt_ns() < curr_t_ns) {
      data->t_ns = curr_t_ns;
      pim.integrate(*data, accel_cov, gyro_cov);
    }

    return pim;
  }

  void processFrame(int64_t curr_t_ns, OpticalFlowInput::Ptr& new_img_vec) {
    for (const auto& v : new_img_vec->img_data) {
      if (!v.img.get()) return;
    }

    const size_t num_cams = getNumCams();

    // Env-gated SLAM-collapse frontend instrumentation (VIT_COLLAPSE_LOG). The pose-rate collapse
    // is upstream of the VIO (opt/marg stay ~2ms) -> it is here in the optical-flow frontend. Time
    // the whole processFrame and recallPoints() specifically, and log tracked-keypoint count and
    // the patches map size (patches are "never getting deleted" per the TODO in addPoints, and grow
    // unbounded when recall is enabled). Off by default (one getenv).
    static const bool of_log = std::getenv("VIT_COLLAPSE_LOG") != nullptr;
    std::chrono::steady_clock::time_point of_t0, of_rec0, of_rec1;
    // reverb-g2 0019: per-stage stamps for the vit_of line. recall_ms alone under-reported
    // recall's real cost by an order of magnitude -- the recall-gated patch build lives in
    // addPoints() and prunePatches() runs after filterPoints(), both outside [of_rec0, of_rec1].
    std::chrono::steady_clock::time_point of_pyr, of_track, of_add, of_filt, of_prune;
    if (of_log) {
      of_t0 = std::chrono::steady_clock::now();
      of_rec0 = of_rec1 = of_t0;
      of_pyr = of_track = of_add = of_filt = of_prune = of_t0;
    }

    if (t_ns < 0) {
      t_ns = curr_t_ns;

      transforms.reset(new OpticalFlowResult);
      transforms->keypoints.resize(num_cams);
      transforms->keypoint_responses.resize(num_cams);
      transforms->tracking_guesses.resize(num_cams);
      transforms->matching_guesses.resize(num_cams);
      transforms->recall_guesses.resize(num_cams);
      transforms->t_ns = t_ns;

      pyramid.reset(new std::vector<ManagedImagePyr<uint16_t>>);
      pyramid->resize(num_cams);

      tbb::parallel_for(tbb::blocked_range<size_t>(0, num_cams), [&](const tbb::blocked_range<size_t>& r) {
        for (size_t i = r.begin(); i != r.end(); ++i) {
          pyramid->at(i).setFromImage(*new_img_vec->img_data[i].img, config.optical_flow_levels);
        }
      });
      new_img_vec->addTime("frontend_pyramid_created");
      new_img_vec->addTime("frontend_tracking_ended");

      transforms->input_images = new_img_vec;
      transforms->input_images->addTime("frontend_recall_ended");

      addPoints();
      filterPoints();
      transforms->input_images->addTime("frontend_filter_ended");
    } else {
      t_ns = curr_t_ns;

      old_pyramid = pyramid;

      pyramid.reset(new std::vector<ManagedImagePyr<uint16_t>>);
      pyramid->resize(num_cams);
      tbb::parallel_for(tbb::blocked_range<size_t>(0, num_cams), [&](const tbb::blocked_range<size_t>& r) {
        for (size_t i = r.begin(); i != r.end(); ++i) {
          pyramid->at(i).setFromImage(*new_img_vec->img_data[i].img, config.optical_flow_levels);
        }
      });
      new_img_vec->addTime("frontend_pyramid_created");
      if (of_log) of_pyr = std::chrono::steady_clock::now();

      OpticalFlowResult::Ptr new_transforms;
      new_transforms.reset(new OpticalFlowResult);
      new_transforms->keypoints.resize(num_cams);
      new_transforms->keypoint_responses.resize(num_cams);
      new_transforms->tracking_guesses.resize(num_cams);
      new_transforms->matching_guesses.resize(num_cams);
      new_transforms->recall_guesses.resize(num_cams);
      new_transforms->t_ns = t_ns;

      SE3 T_i1 = latest_state->T_w_i.template cast<Scalar>();
      SE3 T_i2 = predicted_state->T_w_i.template cast<Scalar>();
      for (size_t i = 0; i < num_cams; i++) {
        SE3 T_c1 = T_i1 * calib.T_i_c[i];
        SE3 T_c2 = T_i2 * calib.T_i_c[i];
        SE3 T_c1_c2 = T_c1.inverse() * T_c2;
        trackPoints(old_pyramid->at(i), pyramid->at(i),  //
                    transforms->keypoints[i], new_transforms->keypoints[i],
                    new_transforms->tracking_guesses[i],  //
                    new_img_vec->masks.at(i), new_img_vec->masks.at(i), T_c1_c2, i, i);
      }
      new_img_vec->addTime("frontend_tracking_ended");
      if (of_log) of_track = std::chrono::steady_clock::now();

      transforms = new_transforms;
      transforms->input_images = new_img_vec;

      for (size_t i = 0; i < num_cams; i++) updateCellCounts(i);

      if (of_log) of_rec0 = std::chrono::steady_clock::now();
      if (config.optical_flow_recall_enable) recallPoints();
      if (of_log) of_rec1 = std::chrono::steady_clock::now();
      transforms->input_images->addTime("frontend_recall_ended");
      addPoints();
      if (of_log) of_add = std::chrono::steady_clock::now();
      filterPoints();
      if (of_log) of_filt = std::chrono::steady_clock::now();
      if (config.optical_flow_recall_enable) prunePatches();  // reverb-g2 0014, see the method
      if (of_log) of_prune = std::chrono::steady_clock::now();
      transforms->input_images->addTime("frontend_filter_ended");
    }

    if (output_queue && frame_counter % config.optical_flow_skip_frames == 0) {
      transforms->input_images->addTime("frontend_keypoints_pushed");
      if (output_nonblock) {
        // Drop-oldest instead of blocking, the same policy 0001 gave the state output
        // queue and 0002 gave the image input queue -- this queue was the last blocking
        // reservoir on the live path. Measured 2026-08-17 (lab, real G2, SLAM +
        // constellation + both controllers): with the backend saturated at ~63-66 ms per
        // frame, the stock capacity-10 blocking queue filled once during an early burst
        // and never drained (arrival rate == service rate), pinning delivered-pose age at
        // capacity x service time = ~632 ms -- T192/T194's "magic number", finally
        // sourced. The wearer feels that as head motion reflected ~1 s late. When the
        // queue is not full, try_push succeeds first try and this is a strict no-op
        // relative to the blocking push.
        while (!output_queue->try_push(transforms)) {
          OpticalFlowResult::Ptr dropped;
          if (output_queue->try_pop(dropped)) output_results_dropped++;
        }
      } else {
        output_queue->push(transforms);
      }
    }

    if (of_log) {
      auto of_t1 = std::chrono::steady_clock::now();
      size_t nkp = 0;
      if (transforms) {
        for (size_t i = 0; i < transforms->keypoints.size(); i++) nkp += transforms->keypoints[i].size();
      }
      double total_ms = std::chrono::duration<double, std::milli>(of_t1 - of_t0).count();
      double recall_ms = std::chrono::duration<double, std::milli>(of_rec1 - of_rec0).count();
      auto ms = [](std::chrono::steady_clock::time_point a, std::chrono::steady_clock::time_point b) {
        return std::chrono::duration<double, std::milli>(b - a).count();
      };
      // 0019: stage deltas (first frame / non-log frames print zeros). detect_ms = addPoints()
      // = FAST detection + cam0->camN matching + (recall on) the pyramid patch build.
      std::cout << "vit_of total_ms=" << total_ms << " recall_ms=" << recall_ms << " keypoints=" << nkp
                << " patches=" << patches.size() << " outq_dropped=" << output_results_dropped
                << " pyr_ms=" << ms(of_t0, of_pyr) << " track_ms=" << ms(of_pyr, of_track)
                << " detect_ms=" << ms(of_rec1, of_add) << " filter_ms=" << ms(of_add, of_filt)
                << " prune_ms=" << ms(of_filt, of_prune) << std::endl;
    }

    frame_counter++;
  }

  void trackPoints(const ManagedImagePyr<uint16_t>& pyr_1, const ManagedImagePyr<uint16_t>& pyr_2,  //
                   const Keypoints& keypoint_map_1, Keypoints& keypoint_map_2, Keypoints& guesses,  //
                   const Masks& masks1, const Masks& masks2, const SE3& T_c1_c2, size_t cam1, size_t cam2) const {
    size_t num_points = keypoint_map_1.size();

    std::vector<KeypointId> ids;
    Eigen::aligned_vector<Keypoint> init_vec;

    ids.reserve(num_points);
    init_vec.reserve(num_points);

    for (const auto& [kpid, affine] : keypoint_map_1) {
      ids.push_back(kpid);
      init_vec.push_back(affine);
    }

    tbb::concurrent_unordered_map<KeypointId, Keypoint, std::hash<KeypointId>> result, guesses_tbb;

    bool tracking = cam1 == cam2;
    bool matching = cam1 != cam2;
    MatchingGuessType guess_type = config.optical_flow_matching_guess_type;
    bool match_guess_uses_depth = guess_type != MatchingGuessType::SAME_PIXEL;
    const bool use_depth = tracking || (matching && match_guess_uses_depth);
    const double depth = depth_guess;

    auto compute_func = [&](const tbb::blocked_range<size_t>& range) {
      for (size_t r = range.begin(); r != range.end(); ++r) {
        const KeypointId id = ids[r];

        const Eigen::AffineCompact2f& transform_1 = init_vec[r];
        Eigen::AffineCompact2f transform_2 = transform_1;

        auto t1 = transform_1.translation();
        auto t2 = transform_2.translation();

        if (masks1.inBounds(t1.x(), t1.y())) continue;

        bool valid = true;

        Eigen::Vector2f off{0, 0};

        if (use_depth) {
          Vector2 t2_guess;
          Scalar _;
          calib.projectBetweenCams(t1, depth, t2_guess, _, T_c1_c2, cam1, cam2);
          off = t2 - t2_guess;
        }

        t2 -= off;  // This modifies transform_2

        if (show_gui) { guesses_tbb[id] = transform_2; }

        valid = t2(0) >= 0 && t2(1) >= 0 && t2(0) < w && t2(1) < h;
        if (!valid) continue;

        valid = trackPoint(pyr_1, pyr_2, transform_1, transform_2);
        if (!valid) continue;

        if (masks2.inBounds(t2.x(), t2.y())) continue;

        Eigen::AffineCompact2f transform_1_recovered = transform_2;
        auto t1_recovered = transform_1_recovered.translation();

        t1_recovered += off;

        valid = trackPoint(pyr_2, pyr_1, transform_2, transform_1_recovered);
        if (!valid) continue;

        Scalar dist2 = (t1 - t1_recovered).squaredNorm();

        if (dist2 < config.optical_flow_max_recovered_dist2) { result[id] = transform_2; }
      }
    };

    tbb::blocked_range<size_t> range(0, num_points);
    tbb::parallel_for(range, compute_func);

    keypoint_map_2.clear();
    keypoint_map_2.insert(result.begin(), result.end());
    guesses.clear();
    guesses.insert(guesses_tbb.begin(), guesses_tbb.end());
  }

  inline bool trackPoint(const ManagedImagePyr<uint16_t>& old_pyr, const ManagedImagePyr<uint16_t>& pyr,
                         const Eigen::AffineCompact2f& old_transform, Eigen::AffineCompact2f& transform) const {
    bool patch_valid = true;

    transform.linear().setIdentity();

    for (int level = config.optical_flow_levels; level >= 0 && patch_valid; level--) {
      const Scalar scale = 1 << level;

      transform.translation() /= scale;

      PatchT p(old_pyr.lvl(level), old_transform.translation() / scale);

      patch_valid &= p.valid;
      if (patch_valid) {
        // Perform tracking on current level
        patch_valid &= trackPointAtLevel(pyr.lvl(level), p, transform);
      }

      transform.translation() *= scale;
    }

    transform.linear() = old_transform.linear() * transform.linear();

    return patch_valid;
  }

  inline bool trackPointAtLevel(const Image<const uint16_t>& img_2, const PatchT& dp, Eigen::AffineCompact2f& transform,
                                Scalar* out_error = nullptr) const {
    bool patch_valid = true;

    for (int iteration = 0; patch_valid && iteration < config.optical_flow_max_iterations; iteration++) {
      typename PatchT::VectorP res;

      typename PatchT::Matrix2P transformed_pat = transform.linear().matrix() * PatchT::pattern2;
      transformed_pat.colwise() += transform.translation();

      patch_valid &= dp.residual(img_2, transformed_pat, res);

      if (out_error) *out_error = res.norm();

      if (patch_valid) {
        const Vector3 inc = -dp.H_se2_inv_J_se2_T * res;

        // avoid NaN in increment (leads to SE2::exp crashing)
        patch_valid &= inc.array().isFinite().all();

        // avoid very large increment
        patch_valid &= inc.template lpNorm<Eigen::Infinity>() < 1e6;

        if (patch_valid) {
          transform *= SE2::exp(inc).matrix();

          const int filter_margin = 2;

          patch_valid &= img_2.InBounds(transform.translation(), filter_margin);
        }
      }
    }

    return patch_valid;
  }

  inline bool trackPointFromPyrPatch(const ManagedImagePyr<uint16_t>& pyr,
                                     const Eigen::aligned_vector<PatchT>& patch_vec,
                                     Eigen::AffineCompact2f& transform) const {
    bool patch_valid = true;

    //! @note For some reason resetting transform linear part would be wrong only in patch_optical_flow?
    // transform.linear().setIdentity();

    for (int level = config.optical_flow_levels; level >= 0 && patch_valid; level--) {
      const Scalar scale = 1 << level;

      transform.translation() /= scale;

      const auto& p = patch_vec[level];
      patch_valid &= p.valid;
      if (patch_valid) {  // Perform tracking on current level
        Scalar error = -1;
        patch_valid &= trackPointAtLevel(pyr.lvl(level), p, transform, &error);
        patch_valid &= error <= config.optical_flow_recall_max_patch_norms.at(level);
      }

      transform.translation() *= scale;
    }

    return patch_valid;
  }

  /**
   * @brief Project the landmarks into the current frame.
   * Returns the landmarks that are in the frame along with their corresponding 2D projections.
   *
   * @param[in] cam_id: The camera id of the current frame.
   * @param[out] landmarks: A reference where landmarks will be returned.
   * @param[out] projections: A reference where the landmark's projections will be returned.
   */
  Eigen::aligned_map<LandmarkId, Vector2> getProjectedLandmarks(size_t cam_id) const {
    using Eigen::Matrix4Xf, Eigen::Map, Eigen::aligned_vector, Eigen::Vector4f, Eigen::Aligned;

    SE3 T_i1 = predicted_state->T_w_i.template cast<Scalar>();
    SE3 T_i_cj = calib.T_i_c[cam_id];
    SE3 T_w_cj = T_i1 * T_i_cj;
    SE3 T_cj_w = T_w_cj.inverse();

    const aligned_vector<LandmarkId>& lmids = latest_lm_bundle->lmids;
    const aligned_vector<Vector4f>& lms = latest_lm_bundle->lms;
    const aligned_vector<Vector4f> cj_xyz_vec(lms.size());

    Map<Matrix4Xf, Aligned> w_xyz((float*)lms.data(), 4, lms.size());
    Map<Matrix4Xf, Aligned> cj_xyz((float*)cj_xyz_vec.data(), 4, cj_xyz_vec.size());
    cj_xyz.noalias() = T_cj_w.matrix() * w_xyz;

    aligned_vector<Vector2> cj_uvs;
    std::vector<bool> valid_uvs;
    calib.intrinsics[cam_id].project(cj_xyz_vec, cj_uvs, valid_uvs);

    // TODO: optionally make project() use prefilled valid_uvs and prefill with already tracked
    if (!config.optical_flow_recall_over_tracking) {  // Optionally skip recall for already tracked lms
      // NOTE: With the already_tracked check, this works like patch-OF with fallback
      // to f2f-OF without the check it works as f2f-OF with fallback to patch-OF.
      for (size_t i = 0; i < lms.size(); i++)
        valid_uvs[i] = valid_uvs[i] && transforms->keypoints.at(cam_id).count(lmids[i]) == 0;
    }

    const Masks& masks = transforms->input_images->masks.at(cam_id);
    for (size_t i = 0; i < lms.size(); i++)
      valid_uvs[i] = valid_uvs[i] && !masks.inBounds(cj_uvs[i].x(), cj_uvs[i].y());

    // Safe radius check
    Scalar sr = config.optical_flow_image_safe_radius;  // TODO: This should come from calib not config
    Vector2 center{w / 2, h / 2};
    if (sr != 0)
      for (size_t i = 0; i < lms.size(); i++) valid_uvs[i] = valid_uvs[i] && (cj_uvs[i] - center).norm() <= sr;

    // In-bounds check
    for (size_t i = 0; i < lms.size(); i++)
      valid_uvs[i] = valid_uvs[i] && cj_uvs[i].x() >= 0 && cj_uvs[i].x() < w && cj_uvs[i].y() >= 0 && cj_uvs[i].y() < h;

    Eigen::aligned_map<LandmarkId, Vector2> projections;
    for (size_t i = 0; i < lms.size(); i++)
      if (valid_uvs[i]) projections[lmids[i]] = cj_uvs[i];

    return projections;
  }

  //! Recover tracks from older landmarks into the current frame
  //! TODO: Parallelize recall
  void recallPointsForCamera(size_t cam_id) {
    if (latest_lm_bundle == nullptr) return;

    recalls[cam_id].clear();

    // Project the landmarks from the map into the new frame to obtain their projections.
    Eigen::aligned_map<LandmarkId, Vector2> projections = getProjectedLandmarks(cam_id);

    for (const auto& [lm_id, proj_pos] : projections) {
      Eigen::AffineCompact2f proj_pose = Eigen::AffineCompact2f::Identity();
      proj_pose.translation() = proj_pos;
      if (show_gui) transforms->recall_guesses.at(cam_id)[lm_id] = proj_pose;

      // Optionally cap recalls to max number of points in gridcell
      if (config.optical_flow_recall_num_points_cell)
        if (getCellCount(proj_pos, cam_id) >= config.optical_flow_detection_num_points_cell) continue;

      // reverb-g2 0014: find(), not at() -- prunePatches() may have dropped this id (a bundle
      // landmark unseen for longer than the grace window), and a missing patch must mean
      // "cannot recall this one", never std::out_of_range in the frontend thread.
      auto patch_it = patches.find(lm_id);
      if (patch_it == patches.end()) continue;
      Eigen::aligned_vector<PatchT>& lm_patch = patch_it->second;
      Eigen::AffineCompact2f curr_pose = proj_pose;
      bool valid = trackPointFromPyrPatch(pyramid->at(cam_id), lm_patch, curr_pose);
      if (!valid) continue;

      // Optionally limit recalled patch reprojected distance
      if (config.optical_flow_recall_max_patch_dist > 0) {
        float max_patch_dist = config.optical_flow_recall_max_patch_dist / 100 * w;
        valid &= (curr_pose.translation() - proj_pos).norm() <= max_patch_dist;
        if (!valid) continue;
      }

      if (config.optical_flow_recall_update_patch_viewpoint) {
        // Update patch viewpoint, see point 2 of the following discussion
        // https://gitlab.com/VladyslavUsenko/basalt/-/issues/69#note_906947578
        // TODO: Efficiently storing more than one patch for the same feature from
        // multiple viewpoints could yield even more accurate feature detection.
        for (int l = 0; l <= config.optical_flow_levels; l++) {
          Scalar scale = 1 << l;
          Vector2 pos_scaled = curr_pose.translation() / scale;
          lm_patch[l] = PatchT(pyramid->at(0).lvl(l), pos_scaled);
        }
      }

      addKeypoint(cam_id, lm_id, curr_pose);
      recalls[cam_id][lm_id] = curr_pose;
    }
  }

  void recallPoints() {
    size_t max_cams = config.optical_flow_recall_all_cams ? getNumCams() : 1;
    for (size_t i = 0; i < max_cams; i++) recallPointsForCamera(i);
  }

  //! Bound the recall patch map (reverb-g2 patch 0014, 2026-08-27). addPointsForCamera() saves a
  //! pyramid patch for EVERY newly detected keypoint when recall is on, and nothing ever erased
  //! them ("TODO: Patches are never getting deleted"). Measured live on a G2 at rest:
  //! +1953 patches/frame, 7.5 M patches and an 18 GB RSS after three minutes -- an OOM in the
  //! making on a 32 GB box, which is what kept recall unusable here even though the same run
  //! showed it lifting the backend's landmark count ~6x (p50 12 -> 70 at rest).
  //!
  //! A patch is only ever READ by recallPointsForCamera(), for ids in latest_lm_bundle (the
  //! backend's live landmark set). So a patch is worth keeping only while its id is either still
  //! tracked in some camera or present in the latest bundle. Everything else is erased once it
  //! has been absent from both for `grace` frames -- the bundle arrives asynchronously from the
  //! backend a few frames behind the frontend, and the grace covers that lag with margin. The
  //! sweep runs once a second (every 30 frames); the per-frame cost is one map write per live id.
  //! BASALT_RECALL_PATCH_GRACE_FRAMES overrides the grace (default 90 = 3 s at 30 fps); 0 restores
  //! the unbounded behaviour for an A/B.
  void prunePatches() {
    static const int64_t grace = [] {
      const char* e = std::getenv("BASALT_RECALL_PATCH_GRACE_FRAMES");
      return e != nullptr ? std::atol(e) : 90L;
    }();
    if (grace <= 0) return;
    const int64_t now = static_cast<int64_t>(frame_counter);
    // reverb-g2 0018: only stamp ids that actually own a patch. Before, bundle ids without a
    // patch (from before a reset, or detected while recall was off) accumulated in
    // patch_last_seen and needed their own full-map scan every 30 frames (below, now gone) --
    // the same unamortized-sweep shape 0016 removed one map over, ~300k entries in one frame.
    // With this guard patch_last_seen is a subset of patches' keys, and the amortized sweep
    // that erases an expired patch erases its stamp too, so nothing is ever left behind.
    for (const auto& kps : transforms->keypoints)
      for (const auto& kv : kps)
        if (patches.count(kv.first) != 0) patch_last_seen[kv.first] = now;
    if (latest_lm_bundle != nullptr)
      for (const auto& id : latest_lm_bundle->lmids)
        if (patches.count(id) != 0) patch_last_seen[id] = now;

    // reverb-g2 0016: amortize the sweep. The first version erased the whole map once every 30
    // frames; measured live (K soak on 0015), every one of those frames cost ~88 ms against
    // ~38 ms for the others -- 63/63 frontend spikes >80 ms landed exactly on the sweep frame.
    // Now: once every 30 frames snapshot the key set (a flat copy of ~200-400k ids, ~1 ms),
    // then check-and-erase 1/29th of that snapshot on each following frame, so the erasures
    // spread evenly. A key inserted after the snapshot is simply looked at next second.
    if (now % 30 == 0) {
      sweep_keys.clear();
      sweep_keys.reserve(patches.size());
      for (const auto& kv : patches) sweep_keys.push_back(kv.first);
      sweep_pos = 0;
    }
    if (sweep_pos < sweep_keys.size()) {
      const size_t per_frame = sweep_keys.size() / 29 + 1;
      const size_t end = std::min(sweep_keys.size(), sweep_pos + per_frame);
      for (; sweep_pos < end; ++sweep_pos) {
        const KeypointId id = sweep_keys[sweep_pos];
        auto seen = patch_last_seen.find(id);
        if (seen == patch_last_seen.end() || now - seen->second > grace) {
          if (seen != patch_last_seen.end()) patch_last_seen.erase(seen);
          patches.erase(id);
        }
      }
    }
    // (0018: the separate every-30-frames full scan of patch_last_seen for patch-less entries
    // is gone -- see the guard above; the comment that called it "a slice per frame" was wrong,
    // it walked the whole map in one frame.)
  }

  Keypoints addPointsForCamera(size_t cam_id) {
    KeypointsData kd;  // Detected new points
    detectKeypointsWithCells(pyramid->at(cam_id).lvl(0), kd, cells.at(cam_id), config.optical_flow_detection_grid_size,
                             config.optical_flow_detection_num_points_cell, config.optical_flow_detection_min_threshold,
                             config.optical_flow_detection_max_threshold, config.optical_flow_image_safe_radius,
                             transforms->input_images->masks.at(cam_id));

    Keypoints new_kpts;
    const size_t n_new = kd.corners.size();

    // reverb-g2 0015 (2026-08-27): with recall on, building the (levels+1) pyramid patches for
    // each of the ~2,000 keypoints detected per frame was the frontend's hot spot -- total_ms
    // p50 28 -> 42-49 ms measured live on a G2, over the 33 ms frame budget -- and the loop was
    // sequential although every patch is independent (each PatchT reads the const pyramid and
    // writes only its own storage). Build them in parallel first, then run the original
    // sequential bookkeeping (id assignment, addKeypoint, map insertion), which is cheap. Same
    // patches, same ids, same order. Keeps the original quirk of sampling pyramid 0 for every
    // camera untouched.
    Eigen::aligned_vector<Eigen::aligned_vector<PatchT>> built;
    if (config.optical_flow_recall_enable && n_new > 0) {
      built.resize(n_new);
      const int levels = config.optical_flow_levels;
      const auto& pyr0 = pyramid->at(0);
      tbb::parallel_for(tbb::blocked_range<size_t>(0, n_new), [&](const tbb::blocked_range<size_t>& r) {
        for (size_t i = r.begin(); i != r.end(); ++i) {
          const Vector2 pos = kd.corners[i].template cast<Scalar>();
          Eigen::aligned_vector<PatchT>& p = built[i];
          p.reserve(levels + 1);
          for (int l = 0; l <= levels; l++) {
            const Scalar scale = 1 << l;
            p.emplace_back(pyr0.lvl(l), pos / scale);
          }
        }
      });
    }

    for (size_t i = 0; i < n_new; i++) {  // Set new points as keypoints
      const Eigen::Vector2d& corner = kd.corners[i];
      const float response = kd.corner_responses[i];

      if (config.optical_flow_recall_enable) {  // Save patch (bounded by prunePatches, 0014)
        patches[last_keypoint_id] = std::move(built[i]);
      }

      auto transform = Eigen::AffineCompact2f::Identity();
      transform.translation() = corner.cast<Scalar>();

      addKeypoint(cam_id, last_keypoint_id, transform, response);
      new_kpts[last_keypoint_id] = transform;

      last_keypoint_id++;
    }

    return new_kpts;
  }

  Masks cam0OverlapCellsMasksForCam(size_t cam_id) const {
    int x_first = x_start + c / 2;
    int y_first = y_start + c / 2;

    int x_last = x_stop + c / 2;
    int y_last = y_stop + c / 2;

    Masks masks;
    for (int y = y_first; y <= y_last; y += c) {
      for (int x = x_first; x <= x_last; x += c) {
        Vector2 ci_uv{x, y};
        Vector2 c0_uv;
        Scalar _;
        bool projected = calib.projectBetweenCams(ci_uv, depth_guess, c0_uv, _, cam_id, 0);
        bool in_bounds = c0_uv.x() >= 0 && c0_uv.x() < w && c0_uv.y() >= 0 && c0_uv.y() < h;
        bool valid = projected && in_bounds;
        if (valid) {
          Rect cell_mask(x - c / 2, y - c / 2, c, c);
          masks.masks.push_back(cell_mask);
        }
      }
    }
    return masks;
  }

  void addPoints() {
    Masks& ms0 = transforms->input_images->masks.at(0);
    Keypoints kpts0 = addPointsForCamera(0);
    transforms->input_images->addTime("frontend_detection_cam0_ended");
    if (config.optical_flow_recall_enable) kpts0.insert(recalls[0].begin(), recalls[0].end());

    for (size_t i = 1; i < getNumCams(); i++) {
      Masks& ms = transforms->input_images->masks.at(i);
      Keypoints& mgs = transforms->matching_guesses.at(i);

      // Match features on areas that overlap with cam0 using optical flow
      auto& pyr0 = pyramid->at(0);
      auto& pyri = pyramid->at(i);
      Keypoints kpts;
      SE3 T_c0_ci = calib.T_i_c[0].inverse() * calib.T_i_c[i];
      trackPoints(pyr0, pyri, kpts0, kpts, mgs, ms0, ms, T_c0_ci, 0, i);
      addKeypoints(i, kpts);
    }
    transforms->input_images->addTime("frontend_matching_ended");

    for (size_t i = 1; i < getNumCams(); i++) {
      Masks& ms = transforms->input_images->masks.at(i);

      // Update masks and detect features on area not overlapping with cam0
      if (!config.optical_flow_detection_nonoverlap) continue;
      ms += cam0OverlapCellsMasksForCam(i);
      Keypoints kpts_no = addPointsForCamera(i);
    }
    transforms->input_images->addTime("frontend_detection_cami_ended");
  }

  void filterPointsForCam(int cam_id) {
    std::set<KeypointId> kp_to_remove;

    std::vector<KeypointId> kpids;
    Eigen::aligned_vector<Eigen::Vector2f> proj0, proj1;

    for (const auto& [kpid, affine] : transforms->keypoints.at(cam_id)) {
      auto it = transforms->keypoints.at(0).find(kpid);

      if (it != transforms->keypoints.at(0).end()) {
        proj0.emplace_back(it->second.translation());
        proj1.emplace_back(affine.translation());
        kpids.emplace_back(kpid);
      }
    }

    Eigen::aligned_vector<Eigen::Vector4f> p3d0, p3d1;
    std::vector<bool> p3d0_success, p3d1_success;

    calib.intrinsics[0].unproject(proj0, p3d0, p3d0_success);
    calib.intrinsics[cam_id].unproject(proj1, p3d1, p3d1_success);

    for (size_t i = 0; i < p3d0_success.size(); i++) {
      if (p3d0_success[i] && p3d1_success[i]) {
        const double epipolar_error = std::abs(p3d0[i].transpose() * E[cam_id] * p3d1[i]);

        if (epipolar_error > config.optical_flow_epipolar_error) { kp_to_remove.emplace(kpids[i]); }
      } else {
        kp_to_remove.emplace(kpids[i]);
      }
    }

    for (int id : kp_to_remove) removeKeypoint(cam_id, id);
  }

  void filterPoints() {
    for (size_t i = 1; i < getNumCams(); i++) { filterPointsForCam(i); }
  }

  void updateCellCounts(size_t cam_id) {
    cells.at(cam_id).setZero(h / c + 1, w / c + 1);
    for (const auto& [lmid, lm] : transforms->keypoints.at(cam_id)) {
      Vector2 p = lm.translation();
      if (p[0] < x_start || p[1] < y_start || p[0] >= x_stop + c || p[1] >= y_stop + c) continue;
      int x = (p[0] - x_start) / c;
      int y = (p[1] - y_start) / c;
      cells.at(cam_id)(y, x)++;
    }
  }

  //! Number of points that are in the grid cell of point xy
  int getCellCount(const Vector2& xy, size_t cam_id) const {
    int x = (xy[0] - x_start) / c;
    int y = (xy[1] - y_start) / c;
    int neighbors = cells.at(cam_id)(y, x);
    return neighbors;
  }

  void addKeypoint(size_t cam_id, KeypointId kpid, Eigen::Affine2f kp, float response = -1.0) {
    int x = (kp.translation().x() - x_start) / c;
    int y = (kp.translation().y() - y_start) / c;
    cells.at(cam_id)(y, x)++;
    transforms->keypoint_responses.at(cam_id)[kpid] = response;
    transforms->keypoints.at(cam_id)[kpid] = kp;
  }

  void addKeypoints(size_t cam_id, Keypoints kpts) {
    for (const auto& [kpid, kp] : kpts) {
      int x = (kp.translation().x() - x_start) / c;
      int y = (kp.translation().y() - y_start) / c;
      cells.at(cam_id)(y, x)++;
    }
    transforms->keypoints.at(cam_id).insert(kpts.begin(), kpts.end());
  }

  void removeKeypoint(size_t cam_id, KeypointId kpid) {
    Vector2 pos = transforms->keypoints.at(cam_id).at(kpid).translation();
    int x = (pos.x() - x_start) / c;
    int y = (pos.y() - y_start) / c;
    cells.at(cam_id)(y, x)--;
    transforms->keypoints.at(cam_id).erase(kpid);
  }

  EIGEN_MAKE_ALIGNED_OPERATOR_NEW
 private:
  Eigen::aligned_unordered_map<KeypointId, Eigen::aligned_vector<PatchT>> patches;
  //! reverb-g2 0014: frame_counter at which each patch id was last tracked or in the landmark
  //! bundle -- what prunePatches() sweeps against. Same key space as `patches`.
  std::unordered_map<KeypointId, int64_t> patch_last_seen;
  //! reverb-g2 0016: snapshot of `patches` keys taken once a second and swept a slice per frame.
  std::vector<KeypointId> sweep_keys;
  size_t sweep_pos = 0;
  Eigen::aligned_vector<Eigen::MatrixXi> cells;  // Number of features in each gridcell
  std::vector<Keypoints> recalls;
  const Vector3d accel_cov;
  const Vector3d gyro_cov;
  const size_t c, w, h, x_start, x_stop, y_start, y_stop;  // Grid properties
};

}  // namespace basalt
