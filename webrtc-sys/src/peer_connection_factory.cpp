/*
 * Copyright 2025 LiveKit, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "livekit/peer_connection_factory.h"

#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "api/audio_codecs/builtin_audio_decoder_factory.h"
#include "api/audio_codecs/builtin_audio_encoder_factory.h"
#include "api/audio/builtin_audio_processing_builder.h"
#include "api/environment/environment_factory.h"
#include "api/field_trials_view.h"
#include "api/peer_connection_interface.h"
#include "api/rtc_error.h"
#include "api/enable_media.h"
#include "api/rtc_event_log/rtc_event_log_factory.h"
#include "api/task_queue/default_task_queue_factory.h"
#include "api/video_codecs/builtin_video_decoder_factory.h"
#include "api/video_codecs/builtin_video_encoder_factory.h"
#include "api/audio/audio_device.h"
#include "api/audio_options.h"
#include "livekit/adm_proxy.h"
#include "livekit/audio_track.h"
#include "livekit/peer_connection.h"
#include "livekit/root_audio_mixer.h"
#include "livekit/root_audio_monitor.h"
#include "livekit/root_audio_processing.h"
#include "livekit/root_denoiser.h"
#include "livekit/root_echo_model.h"
#include "livekit/root_voice_engine_hold.h"
#include "livekit/rtc_error.h"
#include "livekit/rtp_parameters.h"
#include "livekit/video_decoder_factory.h"
#include "livekit/video_encoder_factory.h"
#include "livekit/webrtc.h"
#include "pc/connection_context.h"
#include "pc/peer_connection_factory.h"
#include "pc/peer_connection_factory_proxy.h"
#include "rtc_base/thread.h"
#include "webrtc-sys/src/peer_connection.rs.h"
#include "webrtc-sys/src/peer_connection_factory.rs.h"

namespace livekit_ffi {
namespace {

constexpr char kForcePlayoutDelayFieldTrial[] =
    "WebRTC-ForcePlayoutDelay/min_ms:0,max_ms:0/";
constexpr char kForcePlayoutDelayValue[] = "min_ms:0,max_ms:0";

class ZeroPlayoutDelayFieldTrials final : public webrtc::FieldTrialsView {
 public:
  std::string Lookup(absl::string_view key) const override {
    return key == "WebRTC-ForcePlayoutDelay" ? kForcePlayoutDelayValue : "";
  }

  std::unique_ptr<webrtc::FieldTrialsView> CreateCopy() const override {
    return std::make_unique<ZeroPlayoutDelayFieldTrials>();
  }
};

// Enables SPED (DTLS-in-STUN) via the WebRTC-IceHandshakeDtls field trial.
// SNAP (SCTP-INIT-in-SDP) is intentionally NOT set here: it maps to the
// immutable enable_sctp_snap RTCConfiguration field, so it must be carried on
// the RtcConfiguration (see RtcConfiguration.enable_sctp_snap) to stay
// consistent across create + set_configuration. Enabling it via a field trial
// makes set_configuration fail ("Modifying the configuration in an unsupported
// way").
class EnableWarpFieldTrials final : public webrtc::FieldTrialsView {
 public:
  std::string Lookup(absl::string_view key) const override {
    if (key == "WebRTC-IceHandshakeDtls") {
      return "Enabled";
    }
    return "";
  }

  std::unique_ptr<webrtc::FieldTrialsView> CreateCopy() const override {
    return std::make_unique<EnableWarpFieldTrials>();
  }
};

// LiveKit server's answers give one Opus payload type different fmtp in each
// BUNDLEd section. m150 only logs that collision unless this trial is enabled,
// and then fails SetRemoteDescription; it stays off whatever the default.
constexpr char kSdpBundlePayloadTypeCollisionCheck[] =
    "WebRTC-SdpBundlePayloadTypeCollisionCheck";

class RootAppFieldTrials final : public webrtc::FieldTrialsView {
 public:
  std::string Lookup(absl::string_view key) const override {
    return key == kSdpBundlePayloadTypeCollisionCheck ? "Disabled" : "";
  }

  std::unique_ptr<webrtc::FieldTrialsView> CreateCopy() const override {
    return std::make_unique<RootAppFieldTrials>();
  }
};

class EnableFlexFecFieldTrials final : public webrtc::FieldTrialsView {
 public:
  std::string Lookup(absl::string_view key) const override {
    if (key == "WebRTC-FlexFEC-03" ||
        key == "WebRTC-FlexFEC-03-Advertised") {
      return "Enabled";
    }
    return "";
  }

  std::unique_ptr<webrtc::FieldTrialsView> CreateCopy() const override {
    return std::make_unique<EnableFlexFecFieldTrials>();
  }
};

// An Environment accepts a single FieldTrialsView, so to enable several
// independent trial groups we combine their views into one. Lookup delegates
// to each sub-view and returns the first non-empty result.
class CompositeFieldTrials final : public webrtc::FieldTrialsView {
 public:
  explicit CompositeFieldTrials(
      std::vector<std::unique_ptr<webrtc::FieldTrialsView>> views)
      : views_(std::move(views)) {}

  std::string Lookup(absl::string_view key) const override {
    for (const auto& view : views_) {
      std::string value = view->Lookup(key);
      if (!value.empty()) {
        return value;
      }
    }
    return "";
  }

  std::unique_ptr<webrtc::FieldTrialsView> CreateCopy() const override {
    std::vector<std::unique_ptr<webrtc::FieldTrialsView>> copies;
    copies.reserve(views_.size());
    for (const auto& view : views_) {
      copies.push_back(view->CreateCopy());
    }
    return std::make_unique<CompositeFieldTrials>(std::move(copies));
  }

 private:
  std::vector<std::unique_ptr<webrtc::FieldTrialsView>> views_;
};

// FlexFEC, zero_playout_delay, and enable_warp are independent and may all be
// enabled; their field-trial views are composed into one with RootApp's own.
webrtc::Environment CreateEnvironment(bool zero_playout_delay,
                                      bool enable_warp) {
  std::vector<std::unique_ptr<webrtc::FieldTrialsView>> views;
  views.push_back(std::make_unique<RootAppFieldTrials>());
  // Always advertise and accept FlexFEC repair streams. How much protection a
  // sender generates is set per track through RtpParameters::fec_protection.
  views.push_back(std::make_unique<EnableFlexFecFieldTrials>());
  if (zero_playout_delay) {
    views.push_back(std::make_unique<ZeroPlayoutDelayFieldTrials>());
  }
  if (enable_warp) {
    views.push_back(std::make_unique<EnableWarpFieldTrials>());
  }

  return webrtc::CreateEnvironment(
      std::make_unique<CompositeFieldTrials>(std::move(views)));
}

// CreateModularPeerConnectionFactory (m150), keeping the ConnectionContext so
// platform audio can hold the voice engine as a PeerConnection does.
webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface>
CreateFactoryKeepingContext(
    webrtc::PeerConnectionFactoryDependencies dependencies,
    webrtc::scoped_refptr<webrtc::ConnectionContext>* context) {
  webrtc::Thread* signaling_thread = dependencies.signaling_thread;
  return signaling_thread->BlockingCall(
      [&]() -> webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface> {
        webrtc::Environment env = dependencies.env.has_value()
                                      ? *std::move(dependencies.env)
                                      : webrtc::CreateEnvironment();
        dependencies.env = std::nullopt;
        *context = webrtc::ConnectionContext::Create(env, &dependencies);
        if (!*context) {
          return nullptr;
        }
        auto factory = webrtc::make_ref_counted<webrtc::PeerConnectionFactory>(
            env, *context, &dependencies);
        return webrtc::PeerConnectionFactoryProxy::Create(
            factory->signaling_thread(), factory->worker_thread(), factory);
      });
}

}  // namespace

class PeerConnectionObserver;

PeerConnectionFactory::PeerConnectionFactory(
    std::shared_ptr<RtcRuntime> rtc_runtime)
    : PeerConnectionFactory(std::move(rtc_runtime), false, false) {}

PeerConnectionFactory::PeerConnectionFactory(
    std::shared_ptr<RtcRuntime> rtc_runtime,
    bool zero_playout_delay)
    : PeerConnectionFactory(std::move(rtc_runtime), zero_playout_delay, false) {}

PeerConnectionFactory::PeerConnectionFactory(
    std::shared_ptr<RtcRuntime> rtc_runtime,
    bool zero_playout_delay,
    bool enable_warp)
    : rtc_runtime_(rtc_runtime),
      env_(CreateEnvironment(zero_playout_delay, enable_warp)) {
  webrtc::PeerConnectionFactoryDependencies dependencies;
  dependencies.network_thread = rtc_runtime_->network_thread();
  dependencies.worker_thread = rtc_runtime_->worker_thread();
  dependencies.signaling_thread = rtc_runtime_->signaling_thread();
  dependencies.socket_factory = rtc_runtime_->network_thread()->socketserver();
  dependencies.event_log_factory = std::make_unique<webrtc::RtcEventLogFactory>();
  dependencies.env = env_;

  if (zero_playout_delay) {
    RTC_LOG(LS_INFO) << "WebRTC zero playout delay enabled with field trial: "
                     << kForcePlayoutDelayFieldTrial;
  }

  if (enable_warp) {
    RTC_LOG(LS_INFO) << "WebRTC WARP: SPED enabled via field trial "
                        "WebRTC-IceHandshakeDtls/Enabled/ (SNAP via "
                        "RtcConfiguration.enable_sctp_snap)";
  }

  audio_mixer_ = webrtc::make_ref_counted<RootAudioMixer>();

  // Create AdmProxy - it creates and initializes Platform ADM internally
  adm_proxy_ = rtc_runtime_->worker_thread()->BlockingCall([&] {
    return webrtc::make_ref_counted<livekit_ffi::AdmProxy>(
        env_, rtc_runtime_->worker_thread(), audio_mixer_);
  });

#if !LK_ADM_MOBILE
  // Our APM: the capture post-processor (mute/PTT gate, input volume, levels)
  // behind a decorator that owns the AGC/HPF/AEC/NS policy. Mobile keeps
  // libwebrtc's own APM and its platform voice processing.
  capture_state_ = std::make_shared<RootCaptureState>();
  if constexpr (kRootDenoiserSupported) {
    capture_state_->denoiser_slot = std::make_shared<RootDenoiserSlot>();
  }
  capture_state_->monitor = std::make_shared<RootAudioMonitor>();
  apm_ = CreateRootAudioProcessing(env_, capture_state_,
                                   rtc_runtime_->worker_thread());
  if (!apm_) {
    RTC_LOG(LS_ERROR) << "Failed to build the RootApp audio processing";
    capture_state_ = nullptr;
  }
  adm_proxy_->SetCaptureState(capture_state_);
  if (apm_ && apm_->echo_model()) {
    adm_proxy_->SetPlayoutOpenedSink(
        [apm = apm_](const AdmPlayoutOpened& opened) {
          if (RootEchoModelController* echo_model = apm->echo_model()) {
            if (opened.open) {
              echo_model->OnPlayoutOpened(
                  {opened.system_default, opened.guid, opened.name});
            } else {
              echo_model->OnPlayoutClosed();
            }
          }
        });
  }
#endif

  dependencies.adm = adm_proxy_;
  dependencies.audio_mixer = audio_mixer_;

  auto video_encoder_factory =
      std::make_unique<livekit_ffi::VideoEncoderFactory>();
  video_encoder_factory_ = video_encoder_factory.get();
  dependencies.video_encoder_factory = std::move(video_encoder_factory);
  dependencies.video_decoder_factory =
      std::move(std::make_unique<livekit_ffi::VideoDecoderFactory>());
  dependencies.audio_encoder_factory = webrtc::CreateBuiltinAudioEncoderFactory();
  dependencies.audio_decoder_factory = webrtc::CreateBuiltinAudioDecoderFactory();
  if (apm_) {
    dependencies.audio_processing_builder = webrtc::CustomAudioProcessing(apm_);
  } else {
    dependencies.audio_processing_builder =
        std::make_unique<webrtc::BuiltinAudioProcessingBuilder>();
  }

  webrtc::EnableMedia(dependencies);
  webrtc::scoped_refptr<webrtc::ConnectionContext> context;
  peer_factory_ =
      CreateFactoryKeepingContext(std::move(dependencies), &context);

#if !LK_ADM_MOBILE
  if (context) {
    engine_hold_ = std::make_shared<RootVoiceEngineHold>(
        rtc_runtime_->worker_thread(), context);
  }
#endif
  audio_device_ = std::make_shared<AudioDeviceController>(
      rtc_runtime_, adm_proxy_, audio_mixer_, apm_, capture_state_,
      engine_hold_);

  if (peer_factory_.get() == nullptr) {
    RTC_LOG_ERR(LS_ERROR) << "Failed to create PeerConnectionFactory";
    return;
  }
}

PeerConnectionFactory::~PeerConnectionFactory() {
  RTC_LOG(LS_VERBOSE) << "PeerConnectionFactory::~PeerConnectionFactory()";

  if (engine_hold_) {
    engine_hold_->Shutdown();
  }
  peer_factory_ = nullptr;
  audio_device_ = nullptr;
  rtc_runtime_->worker_thread()->BlockingCall(
      [this] { adm_proxy_ = nullptr; });
}

std::shared_ptr<PeerConnection> PeerConnectionFactory::create_peer_connection(
    RtcConfiguration config,
    rust::Box<PeerConnectionObserverWrapper> observer) const {
  std::shared_ptr<PeerConnection> pc = std::make_shared<PeerConnection>(
      rtc_runtime_, peer_factory_, std::move(observer));

  if (!pc->Initialize(to_native_rtc_configuration(config))) {
    throw BridgeException(serialize_error(to_error(webrtc::RTCError(
        webrtc::RTCErrorType::INTERNAL_ERROR, "failed to initialize pc"))));
  }

  return pc;
}

std::shared_ptr<VideoTrack> PeerConnectionFactory::create_video_track(
    rust::String label,
    std::shared_ptr<VideoTrackSource> source) const {
  return std::static_pointer_cast<VideoTrack>(
      rtc_runtime_->get_or_create_media_stream_track(
          peer_factory_->CreateVideoTrack(source->get(), label.c_str())));
}

std::shared_ptr<AudioTrack> PeerConnectionFactory::create_audio_track(
    rust::String label,
    std::shared_ptr<AudioTrackSource> source) const {
  return std::static_pointer_cast<AudioTrack>(
      rtc_runtime_->get_or_create_media_stream_track(
          peer_factory_->CreateAudioTrack(label.c_str(), source->get().get())));
}

// The device track owns the APM settings: AEC and WebRTC NS as asked. On
// desktop, software processing only (an automatic mode would turn on Windows'
// voice capture DMO when it exists) and AGC1 off (it targets the OS mic
// level); mobile keeps the platform's voice processing and AGC.
std::shared_ptr<AudioTrack> PeerConnectionFactory::create_device_audio_track(
    rust::String label,
    bool echo_cancellation,
    bool noise_suppression) const {
  webrtc::AudioOptions audio_options;
  audio_options.echo_cancellation = echo_cancellation;
  audio_options.noise_suppression = noise_suppression;
#if LK_ADM_MOBILE
  audio_options.auto_gain_control = true;
#else
  audio_options.echo_cancellation_mode = webrtc::AudioProcessingMode::kSoftware;
  audio_options.noise_suppression_mode = webrtc::AudioProcessingMode::kSoftware;
  audio_options.auto_gain_control = false;
  audio_options.highpass_filter = true;
#endif

  webrtc::scoped_refptr<webrtc::AudioSourceInterface> audio_source =
      peer_factory_->CreateAudioSource(audio_options);

  if (!audio_source) {
    RTC_LOG(LS_ERROR) << "Failed to create device audio source";
    return nullptr;
  }

  webrtc::scoped_refptr<webrtc::AudioTrackInterface> track =
      peer_factory_->CreateAudioTrack(label.c_str(), audio_source.get());
  if (!track) {
    RTC_LOG(LS_ERROR) << "Failed to create device audio track";
    return nullptr;
  }
  adm_proxy_->SetDeviceTrackProcessing(echo_cancellation, noise_suppression);

  return std::static_pointer_cast<AudioTrack>(
      rtc_runtime_->get_or_create_media_stream_track(track));
}

RtpCapabilities PeerConnectionFactory::rtp_sender_capabilities(
    MediaType type) const {
  return to_rust_rtp_capabilities(peer_factory_->GetRtpSenderCapabilities(
      static_cast<webrtc::MediaType>(type)));
}

RtpCapabilities PeerConnectionFactory::rtp_receiver_capabilities(
    MediaType type) const {
  return to_rust_rtp_capabilities(peer_factory_->GetRtpReceiverCapabilities(
      static_cast<webrtc::MediaType>(type)));
}

rust::Vec<rust::String> PeerConnectionFactory::video_encoder_backend_codecs(
    VideoEncoderBackend backend) const {
  rust::Vec<rust::String> codecs;
  if (!peer_factory_) {
    return codecs;
  }
  for (const auto& codec : video_encoder_factory_->BackendCodecs(backend)) {
    codecs.push_back(codec);
  }
  return codecs;
}

std::shared_ptr<AudioDeviceController> PeerConnectionFactory::audio_device() const {
  return audio_device_;
}

bool PeerConnectionFactory::zero_playout_delay_enabled() const {
  return env_.field_trials().Lookup("WebRTC-ForcePlayoutDelay") ==
         kForcePlayoutDelayValue;
}

rust::String PeerConnectionFactory::field_trial(rust::Str key) const {
  return rust::String(env_.field_trials().Lookup(
      absl::string_view(key.data(), key.size())));
}

std::shared_ptr<PeerConnectionFactory> create_peer_connection_factory() {
  return std::make_shared<PeerConnectionFactory>(RtcRuntime::create());
}

std::shared_ptr<PeerConnectionFactory>
create_peer_connection_factory_with_zero_playout_delay() {
  return std::make_shared<PeerConnectionFactory>(RtcRuntime::create(), true);
}

std::shared_ptr<PeerConnectionFactory>
create_peer_connection_factory_with_options(bool zero_playout_delay,
                                            bool enable_warp) {
  return std::make_shared<PeerConnectionFactory>(RtcRuntime::create(),
                                                 zero_playout_delay,
                                                 enable_warp);
}

}  // namespace livekit_ffi
