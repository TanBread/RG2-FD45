/**
BSD 3-Clause License

This file is part of the Basalt project.
https://gitlab.com/VladyslavUsenko/basalt-headers.git

Copyright (c) 2022-2024, Collabora Ltd.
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

@file
@brief Implementation for the VIT interface
@author Mateo de Mayo <mateo.demayo@collabora.com>
@author Simon Zeni <simon.zeni@collabora.com>
*/

#include <basalt/io/marg_data_io.h>
#include <basalt/optical_flow/optical_flow.h>
#include <basalt/serialization/headers_serialization.h>
#include <basalt/utils/vio_config.h>
#include <basalt/vi_estimator/vio_estimator.h>
#include <basalt/calibration/calibration.hpp>
#include <basalt/vit/vit_tracker.hpp>
#include <vit_implementation_helper.hpp>
#include "vit_tracker_ui.hpp"

#include <tbb/concurrent_queue.h>
#include <tbb/global_control.h>
#include <CLI/CLI.hpp>
#include <opencv2/core/mat.hpp>
#include <sophus/se3.hpp>

#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <fstream>
#include <memory>
#include <string>
#include <thread>

static std::array timing_titles = {
    "frames_original_timestamp",
    "frames_read_started",
    "frames_read",
    "frames_pushed",
    "frontend_frames_received",  // < Basalt computation starts
    "frontend_preintegration_computed",
    "frontend_pyramid_created",
    "frontend_tracking_ended",
    "frontend_recall_ended",
    "frontend_detection_cam0_ended",
    "frontend_matching_ended",
    "frontend_detection_cami_ended",
    "frontend_filter_ended",
    "frontend_keypoints_pushed",
    "backend_keypoints_received",
    "backend_observations_processed",
    "backend_cumulative_linearization_ended",
    "backend_cumulative_solver_ended",
    "backend_cumulative_backsubstitution_ended",
    "backend_cumulative_error_computed",
    "backend_optimization_ended",
    "backend_marginalization_ended",
    "backend_state_pushed",  // < Basalt computation ends
    "consumer_state_received",
    "consumer_state_pushed",
    "vit_consumer_pose_received",
};

namespace basalt::vit_implementation {

using std::cout;
using std::make_shared;
using std::make_unique;
using std::string;
using std::thread;
using std::vector;

struct Tracker::Implementation {
  // reverb-g2 patch 0017: VIT_CAM_TIME_OFFSET_NS, added to every camera frame timestamp (IMU
  // untouched). Negative = the exposure happened earlier than the host's stamp says.
  int64_t cam_time_offset_ns = 0;

  static constexpr vit_tracker_extension_set_t exts{
      .has_add_camera_calibration = true,
      .has_add_imu_calibration = true,
      .has_pose_timing = true,
      .has_pose_features = true,
  };
  vit_tracker_extension_set_t enabled_exts{
      .has_add_camera_calibration = true,
      .has_add_imu_calibration = true,
      .has_pose_timing = false,
      .has_pose_features = false,
  };

  // Options parsed from unified config file
  bool show_gui = false;
  string cam_calib_path;
  string config_path;
  string marg_data_path;
  bool print_queue = false;
  bool use_double = false;
  bool deterministic = false;
  int num_threads = 1;
  size_t input_frames_dropped = 0;  //!< Frames dropped by push_frame's drop-oldest policy

  // VIO members
  struct {
    bool imu = false;
    vector<bool> cam;
  } calib_data_ready;
  uint32_t cam_count;

  Calibration<double> calib;
  VioConfig vio_config;
  OpticalFlowBase::Ptr opt_flow_ptr;

  VioEstimatorBase::Ptr vio;
  uint32_t expecting_frame = 0;

  // Queues
  std::atomic<bool> running = false;
  tbb::concurrent_bounded_queue<PoseVelBiasState<double>::Ptr> out_state_queue;
  tbb::concurrent_bounded_queue<PoseVelBiasState<double>::Ptr> monado_out_state_queue;
  tbb::concurrent_bounded_queue<OpticalFlowInput::Ptr> *image_data_queue = nullptr;  // Invariant: not null after ctor
  tbb::concurrent_bounded_queue<ImuData<double>::Ptr> *imu_data_queue = nullptr;     // Invariant: not null after ctor

  std::unique_ptr<tbb::global_control> tbb_global_control;

  // Threads
  thread state_consumer_thread;
  thread queues_printer_thread;

  // External Queues
  vit_tracker_ui ui{};
  MargDataSaver::Ptr marg_data_saver;
  // Additional calibration data
  vector<vit::CameraCalibration> added_cam_calibs{};
  vector<vit::ImuCalibration> added_imu_calibs{};

  OpticalFlowInput::Ptr partial_frame;

  explicit Implementation(const vit::Config *config) : show_gui(config->show_ui), cam_count(config->cam_count) {
    cout << "Basalt with cam_count=" << cam_count << ", show_gui=" << show_gui << "\n";

    // Basalt in its current state does not support monocular cameras, although it
    // should be possible to adapt it to do so, see:
    // https://gitlab.com/VladyslavUsenko/basalt/-/issues/2#note_201965760
    // https://gitlab.com/VladyslavUsenko/basalt/-/issues/25#note_362741510
    // https://github.com/DLR-RM/granite
    ASSERT(cam_count > 1, "Basalt doesn't support running with %d cameras", cam_count);
    calib_data_ready.cam.resize(cam_count, false);

    // Bound the output queue in every path, not only when a unified config file was
    // given. pop_state() implements "push the newest, drop the oldest" with
    // `while (!try_push(x)) pop(_)`, which is a no-op on an unbounded queue: the
    // caller-driven path (add_cam/imu_calibration, i.e. how Monado drives this by
    // default) therefore let the queue grow without limit instead of dropping stale
    // states. Same capacity as the config-file path used.
    monado_out_state_queue.set_capacity(32);

    if (config->file == nullptr) {
      // For the pipeline to work now, the user will need to use add_cam/imu_calibration
      return;
    }

    load_unified_config(config->file);

    vio_config.load(config_path);

    // cam-calib is optional now. Leaving it out is what lets a unified config file carry
    // ONLY pipeline settings while the calibration still arrives through
    // add_camera_calibration/add_imu_calibration -- i.e. sweep the VIO config against a
    // real device without hand-writing its calibration in Basalt's own format first.
    if (!cam_calib_path.empty()) {
      load_calibration_data(cam_calib_path);
    } else {
      std::cout << "Basalt: no cam-calib in the config file, expecting calibration from the caller\n";
    }
  }

  static vit::Result get_supported_extensions(vit::TrackerExtensionSet *out_exts) {
    *out_exts = exts;
    return vit::Result::VIT_SUCCESS;
  }

  vit::Result get_enabled_extensions(vit::TrackerExtensionSet *out_exts) const {
    *out_exts = enabled_exts;
    return vit::Result::VIT_SUCCESS;
  }

  vit::Result enable_extension(vit::TrackerExtension ext, bool enable) {
    auto ext_index = (int64_t)ext;
    if (ext_index >= VIT_TRACKER_EXTENSION_COUNT) {
      std::cout << "Invalid extension: " << ext << std::endl;
      return vit::Result::VIT_ERROR_INVALID_VALUE;
    }

    // TODO: Update VIT to remove NOLINTs
    bool supported = ((bool *)&exts)[ext_index];  // NOLINT: cppcoreguidelines-pro-type-cstyle-cast
    if (!supported) {
      std::cout << "Unsupported extension: " << ext << std::endl;
      return vit::Result::VIT_ERROR_NOT_SUPPORTED;
    }

    bool *enabled = &((bool *)&enabled_exts)[ext_index];  // NOLINT: cppcoreguidelines-pro-type-cstyle-cast
    *enabled = enable;

    return vit::Result::VIT_SUCCESS;
  }

  void load_unified_config(const string &unified_config) {
    CLI::App app{"Options for the Basalt SLAM Tracker"};

    app.add_option("--show-gui", show_gui, "Show GUI");
    app.add_option("--cam-calib", cam_calib_path, "Ground-truth camera calibration used for simulation.");
    app.add_option("--config-path", config_path, "Path to config file.")->required();
    app.add_option("--marg-data", marg_data_path, "Path to folder where marginalization data will be stored.");
    app.add_option("--print-queue", print_queue, "Poll and print for queue sizes.");
    app.add_option("--use-double", use_double, "Whether to use a double or single precision pipeline.");
    app.add_option("--deterministic", deterministic, "Make the pipeline output reproducible (some performance impact)");
    app.add_option("--num-threads", num_threads, "Number of threads. 0 for all available. 1 by default.");

    try {
      // While --config-path sets the VIO configuration, --config sets the
      // entire unified Basalt configuration, including --config-path
      app.set_config("--config", unified_config, "Configuration file.", true);
      app.allow_config_extras(false);  // Makes parsing fail on unknown options
      string unique_config = "--config=" + unified_config;
      app.parse(unique_config);
    } catch (const CLI::ParseError &e) {
      app.exit(e);
      ASSERT(false, "Config file error (%s)", unified_config.c_str());
    }

    if (num_threads > 0)
      tbb_global_control =
          std::make_unique<tbb::global_control>(tbb::global_control::max_allowed_parallelism, num_threads);

    cout << "Instantiating Basalt SLAM tracker\n";
    cout << "Using config file: " << app["--config"]->as<string>() << "\n";
    cout << app.config_to_str(true, true) << "\n";
  }

  void load_calibration_data(const string &calib_path) {
    std::ifstream os(calib_path, std::ios::binary);
    if (os.is_open()) {
      cereal::JSONInputArchive archive(os);
      archive(calib);
      uint32_t calib_cam_count = calib.intrinsics.size();
      cout << "Loaded camera with " << calib_cam_count << " cameras\n";
      ASSERT_(calib_cam_count == cam_count);
      calib_data_ready.imu = true;
      for (uint32_t i = 0; i < calib_cam_count; i++) { calib_data_ready.cam.at(i) = true; }
    } else {
      std::cerr << "could not load camera calibration " << calib_path << "\n";
      std::abort();
    }
  }

  void apply_cam_calibration(const vit::CameraCalibration &cam_calib) {
    using Scalar = double;
    size_t i = cam_calib.camera_index;

    const cv::Matx<double, 4, 4> tic(cam_calib.transform);
    Eigen::Matrix3d ric;
    ric << tic(0, 0), tic(0, 1), tic(0, 2), tic(1, 0), tic(1, 1), tic(1, 2), tic(2, 0), tic(2, 1), tic(2, 2);
    Eigen::Quaterniond q(ric);
    Eigen::Vector3d p{tic(0, 3), tic(1, 3), tic(2, 3)};
    ASSERT_(calib.T_i_c.size() == i);
    calib.T_i_c.emplace_back(q, p);

    GenericCamera<double> model;
    const double *d = cam_calib.distortion;
    if (cam_calib.model == vit::CameraDistortion::VIT_CAMERA_DISTORTION_NONE) {
      ASSERT_(cam_calib.distortion_count == 0);
      PinholeCamera<Scalar>::VecN mp;
      mp << cam_calib.fx, cam_calib.fy, cam_calib.cx, cam_calib.cy;
      PinholeCamera pinhole(mp);
      model.variant = pinhole;
    } else if (cam_calib.model == vit::CameraDistortion::VIT_CAMERA_DISTORTION_KB4) {
      ASSERT_(cam_calib.distortion_count == 4);
      KannalaBrandtCamera4<Scalar>::VecN mp;
      mp << cam_calib.fx, cam_calib.fy, cam_calib.cx, cam_calib.cy, d[0], d[1], d[2], d[3];
      KannalaBrandtCamera4 kannala_brandt(mp);
      model.variant = kannala_brandt;
    } else if (cam_calib.model == vit::CameraDistortion::VIT_CAMERA_DISTORTION_RT8) {
      ASSERT_(cam_calib.distortion_count == 9);  // 8 and rpmax
      PinholeRadtan8Camera<Scalar>::VecN mp;
      mp << cam_calib.fx, cam_calib.fy, cam_calib.cx, cam_calib.cy, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7];
      Scalar rpmax = d[8];
      PinholeRadtan8Camera pinhole_radtan8(mp, rpmax);
      model.variant = pinhole_radtan8;
    } else {
      ASSERT(false, "Unsupported camera model (%d)", cam_calib.model);
    }
    ASSERT_(calib.intrinsics.size() == i);
    calib.intrinsics.push_back(model);

    ASSERT_(calib.resolution.size() == i);
    calib.resolution.emplace_back(cam_calib.width, cam_calib.height);

    calib_data_ready.cam.at(i) = true;
  }

  void apply_imu_calibration(const vit::ImuCalibration &imu_calib) {
    using Scalar = double;

    int i = imu_calib.imu_index;
    ASSERT(i == 0, "More than one IMU unsupported (%d)", i);

    static double frequency = -1;
    if (frequency == -1) {
      frequency = imu_calib.frequency;
      calib.imu_update_rate = frequency;
    } else {
      ASSERT(frequency == calib.imu_update_rate, "Unsupported mix of IMU frequencies %lf != %lf", frequency,
             calib.imu_update_rate);
    }

    // Accelerometer calibration

    const vit::InertialCalibration &accel = imu_calib.accel;

    Eigen::Matrix<Scalar, 9, 1> accel_bias_full;
    const cv::Matx<double, 3, 1> abias(accel.offset);
    const cv::Matx<double, 3, 3> atran(accel.transform);

    // TODO: Doing the same as rs_t265.cpp but that's incorrect. We should be doing an LQ decomposition of atran and
    // using L. See https://gitlab.com/VladyslavUsenko/basalt-headers/-/issues/8
    accel_bias_full << abias(0), abias(1), abias(2), atran(0, 0) - 1, atran(1, 0), atran(2, 0), atran(1, 1) - 1,
        atran(2, 1), atran(2, 2) - 1;
    CalibAccelBias<Scalar> accel_bias;
    accel_bias.getParam() = accel_bias_full;
    calib.calib_accel_bias = accel_bias;

    calib.accel_noise_std << accel.noise_std[0], accel.noise_std[1], accel.noise_std[2];
    calib.accel_bias_std << accel.bias_std[0], accel.bias_std[1], accel.bias_std[2];

    // Gyroscope calibration

    const vit::InertialCalibration &gyro = imu_calib.gyro;

    Eigen::Matrix<Scalar, 12, 1> gyro_bias_full;
    const cv::Matx<double, 3, 1> gbias(gyro.offset);
    const cv::Matx<double, 3, 3> gtran(gyro.transform);
    gyro_bias_full << gbias(0), gbias(1), gbias(2), gtran(0, 0) - 1, gtran(1, 0), gtran(2, 0), gtran(0, 1),
        gtran(1, 1) - 1, gtran(2, 1), gtran(0, 2), gtran(1, 2), gtran(2, 2) - 1;
    CalibGyroBias<Scalar> gyro_bias;
    gyro_bias.getParam() = gyro_bias_full;
    calib.calib_gyro_bias = gyro_bias;

    calib.gyro_noise_std << gyro.noise_std[0], gyro.noise_std[1], gyro.noise_std[2];
    calib.gyro_bias_std << gyro.bias_std[0], gyro.bias_std[1], gyro.bias_std[2];

    calib_data_ready.imu = true;
  }

  void print_calibration() {
    std::stringstream ss{};
    {
      cereal::JSONOutputArchive write_to_stream(ss);
      write_to_stream(calib);
    }
    cout << "Calibration: " << ss.str() << "\n";
  }

  void initialize() {
    // Overwrite camera calibration data
    for (const auto &c : added_cam_calibs) { apply_cam_calibration(c); }

    // Overwrite IMU calibration data
    for (const auto &c : added_imu_calibs) { apply_imu_calibration(c); }

    ASSERT(calib_data_ready.imu, "Missing IMU calibration");
    for (size_t i = 0; i < calib_data_ready.cam.size(); i++) {
      ASSERT(calib_data_ready.cam.at(i), "Missing cam%zu calibration", i);
    }

    // VIT_CAM_TIME_OFFSET_NS=<int> (reverb-g2 patch 0017, 2026-08-27): shift every camera frame
    // timestamp by this much before it enters the optical flow / VIO (IMU samples untouched).
    // Why: replaying a wearer's yaw recording offline with the camera stamps moved -10 ms took
    // the drift over ten 400-600 deg/s head turns from 0.96 m to 0.24 m; +10 ms made it 4.2 m
    // (docs/80). Basalt's own calib.cam_time_offset_ns is never applied (the line in
    // sqrt_keypoint_vio.cpp is commented out), so this is the only knob. Env-gated, default 0.
    if (const char *off = std::getenv("VIT_CAM_TIME_OFFSET_NS"); off != nullptr && off[0] != '\0') {
      cam_time_offset_ns = std::strtoll(off, nullptr, 10);
      cout << "VIT_CAM_TIME_OFFSET_NS: camera frame timestamps shifted by " << cam_time_offset_ns << " ns\n";
    }

    // VIT_DUMP_CALIB=<path> (reverb-g2 patch 0013, 2026-08-27): write the exact calibration this
    // tracker is about to run with -- cameras + IMU, already overwritten by whatever the host
    // (Monado's WMR driver) pushed through add_*_calibration above -- as a Basalt calibration
    // JSON, so `basalt_vio --cam-calib <path>` can replay an EUROC_RECORD dataset OFFLINE with
    // the same numbers the live tracker used. No such export existed: the calibration only ever
    // crossed the VIT interface at runtime. Same cereal archive print_calibration() uses;
    // env-gated, default off, no other effect on the tracker.
    if (const char *dump_path = std::getenv("VIT_DUMP_CALIB"); dump_path != nullptr && dump_path[0] != '\0') {
      std::ofstream os(dump_path);
      if (os) {
        {
          cereal::JSONOutputArchive ar(os);
          ar(calib);
        }  // archive destructor closes the JSON before the stream closes
        cout << "VIT_DUMP_CALIB: wrote calibration to " << dump_path << "\n";
      } else {
        cout << "VIT_DUMP_CALIB: could not open " << dump_path << " for writing\n";
      }
    }

    // NOTE: This factory also starts the optical flow
    opt_flow_ptr = OpticalFlowFactory::getOpticalFlow(vio_config, calib);
    opt_flow_ptr->start();
    image_data_queue = &opt_flow_ptr->input_img_queue;
    ASSERT_(image_data_queue != nullptr);

    // The queue's default capacity of 10 is a latency reservoir, not a safety margin: with
    // the optical flow slower than the camera (measured on a G2 rig, 2026-08-13: ~26 fps
    // processed vs 30 fps in) it sits permanently full, so every frame waits ~380 ms in it
    // before the frontend even sees it, and the pose the integrator anchors to ends up
    // 0.5-0.9 s old. vio_enforce_realtime cannot fix this: it drops in the VIO stage,
    // downstream of this queue. Two slots keep the frontend busy while the next frame is
    // being assembled; push_frame's drop-oldest policy (below) does the rest.
    // reverb-g2 0021 (2026-08-28): VIT_QUEUE_DEPTH=<n> sets BOTH live queues (this one and the
    // optical-flow -> VIO queue below) to n instead of 2. Why: with 0020's age_in/age_out on
    // the collapse lines, a worn Aircar session showed exposure -> tracker input at a flat
    // 11 ms and exposure -> pose out at p50 59 / p90 170 / p99 265 ms while the frontend ran
    // 29 / 39 / 53 and the backend ~17 / 32 -- neither stage explains the tail, the 2 + 2
    // queue slots do (4 frames x 33 ms after one slow backend frame). The backend is NOT
    // saturated now (17 ms p50 vs 66 in the 08-17 measurement that chose 2), so depth 1
    // bounds the pose age to ~2 frames + processing and drops a frame only on a real stall.
    // Default 2 = unchanged. Deterministic mode ignores it as before.
    static const long queue_depth = [] {
      const char* e = std::getenv("VIT_QUEUE_DEPTH");
      long v = e != nullptr ? std::atol(e) : 2L;
      return v < 1 ? 1L : (v > 10 ? 10L : v);
    }();
    if (queue_depth != 2) std::cout << "VIT_QUEUE_DEPTH: live queues capped at " << queue_depth << " (default 2)\n";
    image_data_queue->set_capacity(queue_depth);

    vio = VioEstimatorFactory::getVioEstimator(vio_config, calib, constants::g, true, use_double);
    imu_data_queue = &vio->imu_data_queue;
    ASSERT_(imu_data_queue != nullptr);

    // BASALT_VISION_NONBLOCK (default ON): cap the optical-flow -> VIO queue at 2 and
    // push with drop-oldest, mirroring what 0002 did for the image input queue. The stock
    // capacity of 10 is the third and last latency reservoir on the live path: measured
    // 2026-08-17 on the lab G2 under SLAM + constellation + both controllers, the backend
    // saturates at ~63-66 ms/frame, an early burst fills the queue, and with arrival rate
    // == service rate it never drains again -- delivered-pose age locks at capacity x
    // service time = ~632 ms, which is exactly T192/T194's collapse period. Pose RATE
    // stays healthy (~15 Hz), so nothing in the output stream flags it; only the wearer
    // (head motion reflected ~1 s late) and the IN-vs-OUT t_ns delta in VIT_COLLAPSE_LOG
    // see it. Set =0 to restore the stock queue for an A/B. Deterministic mode keeps the
    // stock lossless blocking queue regardless.
    const char* vnb = std::getenv("BASALT_VISION_NONBLOCK");
    const bool vision_nonblock = vnb == nullptr || (vnb[0] != '0' && vnb[0] != 'f' && vnb[0] != 'F');
    if (!deterministic && vision_nonblock) {
      vio->vision_data_queue.set_capacity(queue_depth);  // 0021: was a literal 2
      // Drop-oldest on THIS queue is a measured negative result (2026-08-17, same night,
      // one relaunch later): the backend then only ever sees the newest survivor, frames
      // arrive ~400 ms apart, every one of them crosses the keyframe threshold, and the
      // per-frame cost explodes 66 -> ~400 ms (full optimize+marginalize each time) -- a
      // self-reinforcing ratchet down to 2.5 Hz, WORSE than the latency it was meant to
      // fix. A blocking push into the capacity-2 queue instead propagates backpressure to
      // the input side, where 0002's drop-oldest already sheds load at a rate the backend
      // tolerates (measured equilibrium ~66 ms/frame, most frames non-KF). Kept as an
      // opt-in experiment knob only.
      const char* vdo = std::getenv("BASALT_VISION_DROP_OLDEST");
      opt_flow_ptr->output_nonblock = vdo != nullptr && (vdo[0] == '1' || vdo[0] == 't' || vdo[0] == 'T');
    }

    opt_flow_ptr->output_queue = &vio->vision_data_queue;
    opt_flow_ptr->show_gui = show_gui;
    if (show_gui) {
      ui.initialize(cam_count);
      vio->out_vis_queue = &ui.out_vis_queue;
    };
    vio->out_state_queue = &out_state_queue;
    vio->opt_flow_depth_guess_queue = &opt_flow_ptr->input_depth_queue;
    vio->opt_flow_state_queue = &opt_flow_ptr->input_state_queue;
    vio->opt_flow_lm_bundle_queue = &opt_flow_ptr->input_lm_bundle_queue;

    if (!marg_data_path.empty()) {
      marg_data_saver = make_shared<MargDataSaver>(marg_data_path);
      vio->out_marg_queue = &marg_data_saver->in_marg_queue;
    }
  }

  void start() {
    running = true;
    vio->initialize(Eigen::Vector3d::Zero(), Eigen::Vector3d::Zero());

    if (show_gui) ui.start(vio->getT_w_i_init(), calib, vio_config, opt_flow_ptr, vio);
    if (!deterministic) state_consumer_thread = thread(&Tracker::Implementation::state_consumer, this);
    if (print_queue) queues_printer_thread = thread(&Tracker::Implementation::queues_printer, this);
  }

  void stop() {
    running = false;
    image_data_queue->push(nullptr);
    imu_data_queue->push(nullptr);
    opt_flow_ptr->input_imu_queue.push(nullptr);

    if (print_queue) queues_printer_thread.join();
    if (!deterministic) state_consumer_thread.join();
    if (show_gui) ui.stop();

    // TODO: There is a segfault when closing monado without starting the stream
    // happens in a lambda from keypoint_vio.cpp and ends at line c1alib_bias.hpp:112
  }

  void finalize() const {
    // Only the OpticalFlow gets started by initialize, finish it with this
    image_data_queue->push(nullptr);
  }

  void reset() { vio->scheduleResetState(); }

  void push_imu_sample(const vit::ImuSample *s) {
    // concurrent_bounded_queue expects Erasable and Allocator named
    // requirements for the type, using a pointer because it already is. This is
    // done in the others examples as well but it is far from optimal.
    auto data = make_shared<ImuData<double>>();
    data->t_ns = s->timestamp;
    data->accel = {s->ax, s->ay, s->az};
    data->gyro = {s->wx, s->wy, s->wz};
    imu_data_queue->push(data);
    opt_flow_ptr->input_imu_queue.push(data);
  }

  void push_frame(const vit::ImgSample *s) {
    uint32_t i = s->cam_index;
    ASSERT(expecting_frame == i, "Expected cam%d frame, received cam%d", expecting_frame, i);

    expecting_frame = (expecting_frame + 1) % cam_count;

    if (i == 0) {
      partial_frame = make_shared<OpticalFlowInput>(cam_count);
      partial_frame->show_uimat = ui.get_mat_to_show();

      partial_frame->t_ns = s->timestamp + cam_time_offset_ns;  // patch 0017

      // Initialize stats
      partial_frame->stats.enabled_exts = enabled_exts;
      if (enabled_exts.has_pose_timing) {
        partial_frame->stats.ts = s->timestamp;
        partial_frame->stats.timings.reserve(timing_titles.size());
        partial_frame->stats.timing_titles = timing_titles.data();
        partial_frame->addTime("frames_original_timestamp", s->timestamp);
        partial_frame->addTime("frames_read_started");
      }

      if (enabled_exts.has_pose_features) { partial_frame->stats.features_per_cam.resize(cam_count); }
    } else {
      ASSERT(partial_frame->t_ns == s->timestamp + cam_time_offset_ns, "cam0 and cam%d frame timestamps differ: %ld != %ld", i,
             partial_frame->t_ns, s->timestamp);
    }

    // Forced to use uint16_t here, in place because of cameras with 12-bit grayscale support
    auto &mimg = partial_frame->img_data[i].img;
    mimg = make_shared<ManagedImage<uint16_t>>(s->width, s->height);

    for (uint32_t j = 0; j < s->mask_count; j++) {
      auto &r = s->masks[j];
      partial_frame->masks[i].masks.emplace_back(r.x, r.y, r.w, r.h);
    }

    // TODO figure out format copy to avoid using a cv::Mat
    int type = s->format == VIT_IMAGE_FORMAT_L8 ? CV_8UC1 : CV_8UC3;
    cv::Mat img{(int)s->height, (int)s->width, type, s->data, s->stride};

    for (uint32_t j = 0; j < s->width * s->height; j++) { mimg->ptr[j] = img.at<uchar>(j) << 8; }

    if (i == cam_count - 1) {
      {
        // Env-gated SLAM-collapse instrumentation (T192-T195): input-side rate/queue.
        // Set VIT_COLLAPSE_LOG=1 to enable. Discriminates input starvation / bad
        // timestamps / queue backpressure at collapse onset. Off by default (one getenv).
        static const bool collapse_log = std::getenv("VIT_COLLAPSE_LOG") != nullptr;
        if (collapse_log) {
          static std::chrono::steady_clock::time_point last_in{};
          static int64_t last_in_ts = 0;
          auto now = std::chrono::steady_clock::now();
          double wall_ms = last_in.time_since_epoch().count() == 0
                               ? 0.0
                               : std::chrono::duration<double, std::milli>(now - last_in).count();
          double ts_gap_ms = last_in_ts == 0 ? 0.0 : (double)(partial_frame->t_ns - last_in_ts) / 1e6;
          // reverb-g2 0020: age of the frame at this point = now - its (mid-exposure) stamp.
          // steady_clock is CLOCK_MONOTONIC on glibc, the same clock Monado stamps with, so
          // this is the exposure -> tracker-input latency (USB, decode, hw2mono, queue).
          double age_in_ms = (double)(std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count() -
                                      partial_frame->t_ns) / 1e6;
          std::cout << "vit_collapse IN  wall_ms=" << wall_ms << " frame_ts_gap_ms=" << ts_gap_ms
                    << " imgq=" << image_data_queue->size() << " dropped=" << input_frames_dropped
                    << " t_ns=" << partial_frame->t_ns << " age_in_ms=" << age_in_ms << std::endl;
          last_in = now;
          last_in_ts = partial_frame->t_ns;
        }
      }
      partial_frame->addTime("frames_read");
      partial_frame->addTime("frames_pushed");
      if (deterministic) {
        // Deterministic mode runs caller and frontend in lockstep; dropping would desync it.
        image_data_queue->push(partial_frame);
      } else {
        // Push the newest, drop the oldest -- same policy as monado_out_state_queue above.
        // A blocking push against a full queue parks the caller's camera thread, which
        // back-pressures the integration into dropping frames blindly at its own door while
        // the frames that do get through age in the queue as pure latency. Dropping the
        // OLDEST here keeps the same effective frame rate but always hands the frontend the
        // freshest image there is.
        OpticalFlowInput::Ptr dropped;
        while (!image_data_queue->try_push(partial_frame)) {
          if (image_data_queue->try_pop(dropped)) {
            if (++input_frames_dropped % 300 == 0) {
              std::cout << "vit: input_img_queue dropped " << input_frames_dropped
                        << " frames so far (frontend slower than camera)" << std::endl;
            }
          }
        }
      }
      if (show_gui) ui.update_last_image(partial_frame);
      if (deterministic) pop_state();
    }
  }

  vit::Result pop_pose(vit::Pose **pose) {
    PoseVelBiasState<double>::Ptr state;

    bool popped = monado_out_state_queue.try_pop(state);

    if (popped) {
      // Discard the pose if the caller doesn't request it.
      if (pose == nullptr) { return vit::Result::VIT_SUCCESS; }

      // TODO find another way to give the state to the pose implementation
      // without touching the interface
      Pose *p = new Pose();
      p->impl_ = make_unique<Pose::Implementation>(state);
      assert(p->impl_);
      state->input_images->addTime("vit_consumer_pose_received");

      *pose = static_cast<vit_pose_t *>(p);
    } else {
      *pose = nullptr;
    }

    return vit::Result::VIT_SUCCESS;
  }

  static vit::Result get_timing_titles(vit_tracker_timing_titles *out_titles) {
    if (!exts.has_pose_timing) { return vit::Result::VIT_ERROR_NOT_SUPPORTED; }

    out_titles->count = (sizeof(timing_titles) / sizeof(timing_titles[0]));
    out_titles->titles = &timing_titles[0];

    return vit::Result::VIT_SUCCESS;
  }

 private:
  bool pop_state() {
    PoseVelBiasState<double>::Ptr data;
    PoseVelBiasState<double>::Ptr _;
    out_state_queue.pop(data);
    if (data.get() == nullptr) {
      while (!monado_out_state_queue.try_push(nullptr)) monado_out_state_queue.pop(_);
      return false;
    }
    data->input_images->addTime("consumer_state_received");

    {
      // Env-gated SLAM-collapse instrumentation (T192-T195): output-side rate/latency.
      // This is where the ~1.5 Hz / ~640 ms near-constant collapse is observed. wall_ms is
      // the real output interval; frame_ts_gap_ms is the input-timestamp spacing of the
      // frames that make it out; imgq/dropped expose whether the input queue is backing up.
      static const bool collapse_log = std::getenv("VIT_COLLAPSE_LOG") != nullptr;
      if (collapse_log) {
        static std::chrono::steady_clock::time_point last_out{};
        static int64_t last_out_ts = 0;
        auto now = std::chrono::steady_clock::now();
        double wall_ms = last_out.time_since_epoch().count() == 0
                             ? 0.0
                             : std::chrono::duration<double, std::milli>(now - last_out).count();
        int64_t frame_ts = data->input_images->t_ns;
        double ts_gap_ms = last_out_ts == 0 ? 0.0 : (double)(frame_ts - last_out_ts) / 1e6;
        // reverb-g2 0020: age of the pose at output = exposure -> frontend -> backend -> here.
        double age_out_ms = (double)(std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count() -
                                     frame_ts) / 1e6;
        std::cout << "vit_collapse OUT wall_ms=" << wall_ms << " frame_ts_gap_ms=" << ts_gap_ms
                  << " imgq=" << image_data_queue->size() << " dropped=" << input_frames_dropped
                  << " t_ns=" << frame_ts << " age_out_ms=" << age_out_ms << std::endl;
        last_out = now;
        last_out_ts = frame_ts;
      }
    }

    if (show_gui) ui.log_vio_data(data);

    data->input_images->addTime("consumer_state_pushed");
    while (!monado_out_state_queue.try_push(data)) monado_out_state_queue.pop(_);

    return true;
  }

  void state_consumer() {
    while (pop_state()) continue;
  }

  void queues_printer() {
    while (running) {
      cout << "[in] frames: " << image_data_queue->size() << "/" << image_data_queue->capacity() << " \n"
           << "[in] imu: " << imu_data_queue->size() << "/" << imu_data_queue->capacity() << " \n"
           << "[in] depth: " << opt_flow_ptr->input_depth_queue.unsafe_size() << "/-- \n"
           << "[mid] keypoints: " << opt_flow_ptr->output_queue->size() << "/" << opt_flow_ptr->output_queue->capacity()
           << " \n"
           << "[mid] pose: " << out_state_queue.size() << "/" << out_state_queue.capacity() << "\n"
           << "[out] monado queue: " << monado_out_state_queue.size() << "/" << monado_out_state_queue.capacity()
           << "\n"
           << "[out] ui: " << vio->out_vis_queue->size() << "/" << vio->out_vis_queue->capacity() << "\n";
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    cout << "Finished queues_printer\n";
  }
};

Tracker::Tracker(const vit::Config *config) { impl_ = make_unique<Tracker::Implementation>(config); }

vit::Result Tracker::has_image_format(vit::ImageFormat fmt, bool *out) const {
  switch (fmt) {
    case VIT_IMAGE_FORMAT_L8:
    case VIT_IMAGE_FORMAT_L16: *out = true; break;
    default: std::cerr << "Unknown image format: " << fmt << std::endl; break;
  }

  *out = false;
  return vit::Result::VIT_ERROR_INVALID_VALUE;
}

vit::Result Tracker::get_supported_extensions(vit::TrackerExtensionSet *out) const {
  return impl_->get_supported_extensions(out);
}

vit::Result Tracker::get_enabled_extensions(vit::TrackerExtensionSet *out) const {
  return impl_->get_enabled_extensions(out);
}

vit::Result Tracker::enable_extension(vit::TrackerExtension ext, bool enable) {
  return impl_->enable_extension(ext, enable);
}

vit::Result Tracker::start() {
  impl_->initialize();
  impl_->start();
  return vit::Result::VIT_SUCCESS;
}

vit::Result Tracker::stop() {
  impl_->finalize();
  impl_->stop();
  return vit::Result::VIT_SUCCESS;
}

vit::Result Tracker::reset() {
  impl_->reset();
  return vit::Result::VIT_SUCCESS;
}

vit::Result Tracker::is_running(bool *out_running) const {
  *out_running = impl_->running;
  return vit::Result::VIT_SUCCESS;
}

vit::Result Tracker::push_imu_sample(const vit::ImuSample *sample) {
  impl_->push_imu_sample(sample);
  return vit::Result::VIT_SUCCESS;
}

vit::Result Tracker::push_img_sample(const vit::ImgSample *sample) {
  impl_->push_frame(sample);
  return vit::Result::VIT_SUCCESS;
}

vit::Result Tracker::pop_pose(vit::Pose **pose) { return impl_->pop_pose(pose); }

vit::Result Tracker::get_timing_titles(vit_tracker_timing_titles *out_titles) const {
  return impl_->get_timing_titles(out_titles);
}

vit::Result Tracker::add_imu_calibration(const vit::ImuCalibration *calibration) {
  impl_->added_imu_calibs.push_back(*calibration);
  return vit::Result::VIT_SUCCESS;
}

vit::Result Tracker::add_camera_calibration(const vit::CameraCalibration *calibration) {
  impl_->added_cam_calibs.push_back(*calibration);
  return vit::Result::VIT_SUCCESS;
}

struct Pose::Implementation {
  PoseVelBiasState<double>::Ptr state;

  Implementation(const PoseVelBiasState<double>::Ptr &state) : state(state) {}

  ~Implementation() = default;

  void get_data(vit::PoseData *data) const {
    Sophus::SE3d T_w_i = state->T_w_i;

    data->timestamp = state->t_ns;
    data->px = T_w_i.translation().x();
    data->py = T_w_i.translation().y();
    data->pz = T_w_i.translation().z();
    data->ox = T_w_i.unit_quaternion().x();
    data->oy = T_w_i.unit_quaternion().y();
    data->oz = T_w_i.unit_quaternion().z();
    data->ow = T_w_i.unit_quaternion().w();
    data->vx = state->vel_w_i.x();
    data->vy = state->vel_w_i.y();
    data->vz = state->vel_w_i.z();
  }

  vit::Result get_timing(vit::PoseTiming *out_timing) const {
    const vit::TimeStats &stats = state->input_images->stats;
    if (!stats.enabled_exts.has_pose_timing) { return vit::Result::VIT_ERROR_NOT_ENABLED; }

    out_timing->count = stats.timings.size();
    out_timing->timestamps = stats.timings.data();
    return vit::Result::VIT_SUCCESS;
  }

  vit::Result get_features(uint32_t camera_index, vit::PoseFeatures *out_features) const {
    const vit::TimeStats &stats = state->input_images->stats;
    if (!stats.enabled_exts.has_pose_features) { return vit::Result::VIT_ERROR_NOT_ENABLED; }

    const std::vector<vit::PoseFeature> &f = stats.features_per_cam.at(camera_index);

    out_features->count = f.size();
    out_features->features = f.data();
    return vit::Result::VIT_SUCCESS;
  }
};

vit::Result Pose::get_data(vit::PoseData *data) const {
  impl_->get_data(data);
  return vit::Result::VIT_SUCCESS;
}

vit::Result Pose::get_timing(vit::PoseTiming *out_timing) const { return impl_->get_timing(out_timing); }

vit::Result Pose::get_features(uint32_t camera_index, vit::PoseFeatures *out_features) const {
  return impl_->get_features(camera_index, out_features);
}

}  // namespace basalt::vit_implementation

vit_result_t vit_tracker_create(const vit_config_t *config, vit_tracker_t **out_tracker) {
  try {
    vit::Tracker *tracker = new basalt::vit_implementation::Tracker(config);
    *out_tracker = tracker;
  } catch (const std::exception &exc) {
    std::cerr << exc.what() << std::endl;
    return VIT_ERROR_ALLOCATION_FAILURE;
  }

  return VIT_SUCCESS;
}
