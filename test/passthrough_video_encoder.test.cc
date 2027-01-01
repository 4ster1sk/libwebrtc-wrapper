#include "src/passthrough_video_encoder.h"

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "api/make_ref_counted.h"
#include "api/video/i420_buffer.h"
#include "api/video/video_frame.h"
#include "api/video_codecs/video_encoder.h"
#include "base/refcountedobject.h"
#include "modules/video_coding/include/video_error_codes.h"
#include "src/rtc_video_frame_impl.h"
#include "test/gtest.h"

namespace {

class FakeFallbackVideoEncoder : public webrtc::VideoEncoder {
 public:
  int InitEncode(const webrtc::VideoCodec* codec_settings,
                 const Settings& /*settings*/) override {
    ++init_calls;
    last_simulcast_streams = codec_settings->numberOfSimulcastStreams;
    return WEBRTC_VIDEO_CODEC_OK;
  }
  int32_t RegisterEncodeCompleteCallback(
      webrtc::EncodedImageCallback* callback) override {
    callback_ = callback;
    return WEBRTC_VIDEO_CODEC_OK;
  }
  int32_t Release() override {
    ++release_calls;
    return WEBRTC_VIDEO_CODEC_OK;
  }
  int32_t Encode(const webrtc::VideoFrame& /*frame*/,
                 const std::vector<webrtc::VideoFrameType>* /*frame_types*/)
      override {
    ++encode_calls;
    return WEBRTC_VIDEO_CODEC_OK;
  }
  void SetRates(const RateControlParameters& /*parameters*/) override {}
  EncoderInfo GetEncoderInfo() const override {
    ++get_info_calls;
    EncoderInfo info;
    info.implementation_name = "FakeFallback";
    info.supports_simulcast = true;
    info.scaling_settings = ScalingSettings::kOff;
    return info;
  }

  webrtc::EncodedImageCallback* callback_ = nullptr;
  int init_calls = 0;
  int release_calls = 0;
  int encode_calls = 0;
  int last_simulcast_streams = 0;
  mutable int get_info_calls = 0;
};

class RecordingCallback : public webrtc::EncodedImageCallback {
 public:
  Result OnEncodedImage(
      const webrtc::EncodedImage& encoded_image,
      const webrtc::CodecSpecificInfo* /*codec_specific_info*/) override {
    if (fail_next) {
      fail_next = false;
      return Result(Result::ERROR_SEND_FAILED);
    }
    ++encoded;
    last_size = encoded_image.size();
    return Result(Result::OK);
  }

  void OnFrameDropped(uint32_t /*rtp_timestamp*/,
                      int /*spatial_id*/,
                      bool /*is_end_of_temporal_unit*/) override {
    ++dropped;
  }

  int encoded = 0;
  int dropped = 0;
  size_t last_size = 0;
  bool fail_next = false;
};

class CountingKeyFrameSink : public libwebrtc::RTCKeyFrameRequestSink {
 public:
  explicit CountingKeyFrameSink(int* counter) : counter_(counter) {}
  void OnKeyFrameRequest() override { ++*counter_; }

 private:
  int* counter_;
};

constexpr int64_t kBaseNtpMs = 1000000;

webrtc::VideoEncoder::Settings EncoderSettings() {
  return webrtc::VideoEncoder::Settings(
      webrtc::VideoEncoder::Capabilities{}, /*number_of_cores=*/1,
      /*max_payload_size=*/1200);
}

void InitEncoder(libwebrtc::PassthroughVideoEncoder* encoder,
                 int simulcast_streams = 1) {
  webrtc::VideoCodec codec{};
  codec.codecType = webrtc::kVideoCodecH264;
  codec.numberOfSimulcastStreams = simulcast_streams;
  ASSERT_EQ(encoder->InitEncode(&codec, EncoderSettings()),
            WEBRTC_VIDEO_CODEC_OK);
}

webrtc::VideoFrame MakeEncodedFrame(int index,
                                    bool is_key_frame,
                                    int64_t ntp_time_ms,
                                    int* key_frame_requests = nullptr,
                                    uint64_t source_sequence = 0,
                                    uint32_t rtp_timestamp = 0,
                                    bool use_custom_rtp_ts = false) {
  webrtc::scoped_refptr<libwebrtc::EncodedVideoFrameBuffer> buffer =
      webrtc::make_ref_counted<libwebrtc::EncodedVideoFrameBuffer>(
          std::vector<uint8_t>(2000, static_cast<uint8_t>(index)),
          libwebrtc::RTCEncodedVideoCodec::kH264, 1920, 1080, is_key_frame);
  if (source_sequence > 0) {
    buffer->set_source_sequence(source_sequence);
  }
  if (key_frame_requests) {
    buffer->SetKeyFrameRequestCallback(
        new libwebrtc::RefCountedObject<CountingKeyFrameSink>(
            key_frame_requests));
  }
  const uint32_t effective_rtp_ts =
      use_custom_rtp_ts ? rtp_timestamp
                        : static_cast<uint32_t>(index) * 3000;
  return webrtc::VideoFrame::Builder()
      .set_video_frame_buffer(buffer)
      .set_timestamp_us(static_cast<int64_t>(index) * 33333)
      .set_rtp_timestamp(effective_rtp_ts)
      .set_ntp_time_ms(ntp_time_ms)
      .build();
}

webrtc::VideoFrame MakeI420Frame(int index = 0) {
  webrtc::scoped_refptr<webrtc::I420Buffer> buffer =
      webrtc::I420Buffer::Create(16, 16);
  return webrtc::VideoFrame::Builder()
      .set_video_frame_buffer(buffer)
      .set_timestamp_us(static_cast<int64_t>(index) * 33333)
      .build();
}

std::unique_ptr<libwebrtc::PassthroughVideoEncoder> MakeEncoder(
    FakeFallbackVideoEncoder** fallback) {
  auto owned = std::make_unique<FakeFallbackVideoEncoder>();
  *fallback = owned.get();
  return std::make_unique<libwebrtc::PassthroughVideoEncoder>(
      std::move(owned), webrtc::kVideoCodecH264);
}

TEST(PassthroughVideoEncoderTest, EncodedBufferOnlyAllowsIdentityCropScale) {
  auto buffer = webrtc::make_ref_counted<libwebrtc::EncodedVideoFrameBuffer>(
      std::vector<uint8_t>(16, 1), libwebrtc::RTCEncodedVideoCodec::kH264,
      /*width=*/16, /*height=*/8, /*is_key_frame=*/true);
  EXPECT_FALSE(buffer->ToI420().get());

  auto same = buffer->CropAndScale(/*offset_x=*/0, /*offset_y=*/0,
                                   /*crop_width=*/16, /*crop_height=*/8,
                                   /*scaled_width=*/16, /*scaled_height=*/8);
  EXPECT_EQ(same.get(), static_cast<webrtc::VideoFrameBuffer*>(buffer.get()));
  EXPECT_FALSE(buffer->CropAndScale(/*offset_x=*/0, /*offset_y=*/0,
                                    /*crop_width=*/16, /*crop_height=*/8,
                                    /*scaled_width=*/8, /*scaled_height=*/8)
                   .get());
  EXPECT_FALSE(buffer->CropAndScale(/*offset_x=*/1, /*offset_y=*/0,
                                    /*crop_width=*/16, /*crop_height=*/8,
                                    /*scaled_width=*/16, /*scaled_height=*/8)
                   .get());
}

TEST(PassthroughVideoEncoderTest,
     GetEncoderInfoUsesPassthroughContractUntilFallbackIsDecided) {
  FakeFallbackVideoEncoder* fallback = nullptr;
  auto encoder = MakeEncoder(&fallback);
  RecordingCallback callback;
  ASSERT_EQ(encoder->RegisterEncodeCompleteCallback(&callback),
            WEBRTC_VIDEO_CODEC_OK);

  auto info = encoder->GetEncoderInfo();
  EXPECT_EQ(info.implementation_name, "PassthroughH264");
  EXPECT_TRUE(info.supports_native_handle);
  EXPECT_TRUE(info.has_trusted_rate_controller);
  EXPECT_TRUE(info.is_hardware_accelerated);
  EXPECT_FALSE(info.supports_simulcast);
  EXPECT_EQ(fallback->get_info_calls, 0);

  InitEncoder(encoder.get());
  info = encoder->GetEncoderInfo();
  EXPECT_EQ(info.implementation_name, "PassthroughH264");
  EXPECT_EQ(fallback->get_info_calls, 0);

  int requests = 0;
  ASSERT_EQ(encoder->Encode(
                MakeEncodedFrame(0, true, kBaseNtpMs, &requests, 1), nullptr),
            WEBRTC_VIDEO_CODEC_OK);
  info = encoder->GetEncoderInfo();
  EXPECT_EQ(info.implementation_name, "PassthroughH264");
  EXPECT_EQ(fallback->get_info_calls, 0);
  EXPECT_EQ(callback.encoded, 1);
}

TEST(PassthroughVideoEncoderTest,
     SingleStreamFallbackDelegatesInfoAfterFirstFrame) {
  FakeFallbackVideoEncoder* fallback = nullptr;
  auto encoder = MakeEncoder(&fallback);
  RecordingCallback callback;
  ASSERT_EQ(encoder->RegisterEncodeCompleteCallback(&callback),
            WEBRTC_VIDEO_CODEC_OK);
  InitEncoder(encoder.get());

  EXPECT_EQ(encoder->GetEncoderInfo().implementation_name,
            "PassthroughH264");
  ASSERT_EQ(encoder->Encode(MakeI420Frame(), nullptr), WEBRTC_VIDEO_CODEC_OK);
  EXPECT_EQ(fallback->init_calls, 1);
  EXPECT_EQ(fallback->encode_calls, 1);
  const auto info = encoder->GetEncoderInfo();
  EXPECT_EQ(info.implementation_name, "FakeFallback");
  EXPECT_TRUE(info.supports_simulcast);
  EXPECT_EQ(fallback->get_info_calls, 1);
}

TEST(PassthroughVideoEncoderTest, SimulcastFallsBackAndRejectsEncodedFrames) {
  FakeFallbackVideoEncoder* fallback = nullptr;
  auto encoder = MakeEncoder(&fallback);
  RecordingCallback callback;
  ASSERT_EQ(encoder->RegisterEncodeCompleteCallback(&callback),
            WEBRTC_VIDEO_CODEC_OK);

  InitEncoder(encoder.get(), /*simulcast_streams=*/2);
  EXPECT_EQ(fallback->init_calls, 1);
  EXPECT_EQ(fallback->last_simulcast_streams, 2);
  const auto info = encoder->GetEncoderInfo();
  EXPECT_EQ(info.implementation_name, "FakeFallback");
  EXPECT_TRUE(info.supports_simulcast);
  EXPECT_EQ(fallback->get_info_calls, 1);

  ASSERT_EQ(encoder->Encode(MakeI420Frame(), nullptr), WEBRTC_VIDEO_CODEC_OK);
  EXPECT_EQ(fallback->encode_calls, 1);

  int requests = 0;
  EXPECT_EQ(encoder->Encode(
                MakeEncodedFrame(0, true, kBaseNtpMs, &requests, 1), nullptr),
            WEBRTC_VIDEO_CODEC_ERR_SIMULCAST_PARAMETERS_NOT_SUPPORTED);
  EXPECT_EQ(fallback->encode_calls, 1);
}

TEST(PassthroughVideoEncoderTest, KeyFrameWaitRequestsOnceAndResumes) {
  FakeFallbackVideoEncoder* fallback = nullptr;
  auto encoder = MakeEncoder(&fallback);
  RecordingCallback callback;
  ASSERT_EQ(encoder->RegisterEncodeCompleteCallback(&callback),
            WEBRTC_VIDEO_CODEC_OK);
  InitEncoder(encoder.get());

  int requests = 0;
  ASSERT_EQ(encoder->Encode(
                MakeEncodedFrame(0, false, kBaseNtpMs, &requests, 1), nullptr),
            WEBRTC_VIDEO_CODEC_OK);
  EXPECT_EQ(callback.encoded, 0);
  EXPECT_EQ(requests, 1);

  ASSERT_EQ(encoder->Encode(
                MakeEncodedFrame(1, false, kBaseNtpMs + 33, &requests, 2),
                nullptr),
            WEBRTC_VIDEO_CODEC_OK);
  EXPECT_EQ(callback.encoded, 0);
  EXPECT_EQ(requests, 1);

  ASSERT_EQ(encoder->Encode(
                MakeEncodedFrame(2, true, kBaseNtpMs + 66, &requests, 3),
                nullptr),
            WEBRTC_VIDEO_CODEC_OK);
  EXPECT_EQ(callback.encoded, 1);
  EXPECT_EQ(requests, 1);

  ASSERT_EQ(encoder->Encode(
                MakeEncodedFrame(3, false, kBaseNtpMs + 99, &requests, 4),
                nullptr),
            WEBRTC_VIDEO_CODEC_OK);
  EXPECT_EQ(callback.encoded, 2);
  EXPECT_EQ(requests, 1);
}

TEST(PassthroughVideoEncoderTest, SendErrorArmsKeyFrameWait) {
  FakeFallbackVideoEncoder* fallback = nullptr;
  auto encoder = MakeEncoder(&fallback);
  RecordingCallback callback;
  ASSERT_EQ(encoder->RegisterEncodeCompleteCallback(&callback),
            WEBRTC_VIDEO_CODEC_OK);
  InitEncoder(encoder.get());

  int requests = 0;
  ASSERT_EQ(encoder->Encode(
                MakeEncodedFrame(0, true, kBaseNtpMs, &requests, 1), nullptr),
            WEBRTC_VIDEO_CODEC_OK);
  EXPECT_EQ(callback.encoded, 1);

  callback.fail_next = true;
  EXPECT_EQ(encoder->Encode(
                MakeEncodedFrame(1, false, kBaseNtpMs + 33, &requests, 2),
                nullptr),
            WEBRTC_VIDEO_CODEC_ERROR);
  EXPECT_EQ(callback.encoded, 1);
  EXPECT_EQ(requests, 1);

  ASSERT_EQ(encoder->Encode(
                MakeEncodedFrame(2, false, kBaseNtpMs + 66, &requests, 3),
                nullptr),
            WEBRTC_VIDEO_CODEC_OK);
  EXPECT_EQ(callback.encoded, 1);
  EXPECT_EQ(requests, 1);

  ASSERT_EQ(encoder->Encode(
                MakeEncodedFrame(3, true, kBaseNtpMs + 99, &requests, 4),
                nullptr),
            WEBRTC_VIDEO_CODEC_OK);
  EXPECT_EQ(callback.encoded, 2);
  ASSERT_EQ(encoder->Encode(
                MakeEncodedFrame(4, false, kBaseNtpMs + 132, &requests, 5),
                nullptr),
            WEBRTC_VIDEO_CODEC_OK);
  EXPECT_EQ(callback.encoded, 3);
}

TEST(PassthroughVideoEncoderTest, SequenceGapArmsKeyFrameWait) {
  FakeFallbackVideoEncoder* fallback = nullptr;
  auto encoder = MakeEncoder(&fallback);
  RecordingCallback callback;
  ASSERT_EQ(encoder->RegisterEncodeCompleteCallback(&callback),
            WEBRTC_VIDEO_CODEC_OK);
  InitEncoder(encoder.get());

  int requests = 0;
  ASSERT_EQ(encoder->Encode(
                MakeEncodedFrame(0, true, kBaseNtpMs, &requests, 1), nullptr),
            WEBRTC_VIDEO_CODEC_OK);
  ASSERT_EQ(encoder->Encode(
                MakeEncodedFrame(1, false, kBaseNtpMs + 33, &requests, 2),
                nullptr),
            WEBRTC_VIDEO_CODEC_OK);
  EXPECT_EQ(callback.encoded, 2);

  // Missing source_sequence 3.
  ASSERT_EQ(encoder->Encode(
                MakeEncodedFrame(2, false, kBaseNtpMs + 66, &requests, 4),
                nullptr),
            WEBRTC_VIDEO_CODEC_OK);
  EXPECT_EQ(callback.encoded, 2);
  EXPECT_EQ(requests, 1);

  ASSERT_EQ(encoder->Encode(
                MakeEncodedFrame(3, false, kBaseNtpMs + 99, &requests, 5),
                nullptr),
            WEBRTC_VIDEO_CODEC_OK);
  EXPECT_EQ(callback.encoded, 2);
  EXPECT_EQ(requests, 1);

  ASSERT_EQ(encoder->Encode(
                MakeEncodedFrame(4, true, kBaseNtpMs + 132, &requests, 6),
                nullptr),
            WEBRTC_VIDEO_CODEC_OK);
  EXPECT_EQ(callback.encoded, 3);
}

TEST(PassthroughVideoEncoderTest, NtpGapArmsKeyFrameWait) {
  FakeFallbackVideoEncoder* fallback = nullptr;
  auto encoder = MakeEncoder(&fallback);
  RecordingCallback callback;
  ASSERT_EQ(encoder->RegisterEncodeCompleteCallback(&callback),
            WEBRTC_VIDEO_CODEC_OK);
  InitEncoder(encoder.get());

  int requests = 0;
  ASSERT_EQ(encoder->Encode(
                MakeEncodedFrame(0, true, kBaseNtpMs, &requests, 1), nullptr),
            WEBRTC_VIDEO_CODEC_OK);
  ASSERT_EQ(encoder->Encode(
                MakeEncodedFrame(1, false, kBaseNtpMs + 33, &requests, 2),
                nullptr),
            WEBRTC_VIDEO_CODEC_OK);
  EXPECT_EQ(callback.encoded, 2);

  ASSERT_EQ(encoder->Encode(
                MakeEncodedFrame(2, false, kBaseNtpMs + 600, &requests, 3),
                nullptr),
            WEBRTC_VIDEO_CODEC_OK);
  EXPECT_EQ(callback.encoded, 2);
  EXPECT_EQ(requests, 1);

  ASSERT_EQ(encoder->Encode(
                MakeEncodedFrame(3, true, kBaseNtpMs + 633, &requests, 4),
                nullptr),
            WEBRTC_VIDEO_CODEC_OK);
  EXPECT_EQ(callback.encoded, 3);
}

TEST(PassthroughVideoEncoderTest, ReinitReleasesFallbackAndResetsState) {
  FakeFallbackVideoEncoder* fallback = nullptr;
  auto encoder = MakeEncoder(&fallback);
  RecordingCallback callback;
  ASSERT_EQ(encoder->RegisterEncodeCompleteCallback(&callback),
            WEBRTC_VIDEO_CODEC_OK);
  InitEncoder(encoder.get());
  ASSERT_EQ(encoder->Encode(MakeI420Frame(), nullptr), WEBRTC_VIDEO_CODEC_OK);
  EXPECT_EQ(fallback->init_calls, 1);
  EXPECT_EQ(fallback->release_calls, 0);

  InitEncoder(encoder.get());
  EXPECT_EQ(fallback->release_calls, 1);
  ASSERT_EQ(encoder->Encode(MakeI420Frame(), nullptr), WEBRTC_VIDEO_CODEC_OK);
  EXPECT_EQ(fallback->init_calls, 2);

  FakeFallbackVideoEncoder* passthrough_fallback = nullptr;
  auto passthrough = MakeEncoder(&passthrough_fallback);
  RecordingCallback passthrough_callback;
  ASSERT_EQ(passthrough->RegisterEncodeCompleteCallback(&passthrough_callback),
            WEBRTC_VIDEO_CODEC_OK);
  InitEncoder(passthrough.get());
  int requests = 0;
  ASSERT_EQ(passthrough->Encode(
                MakeEncodedFrame(0, true, kBaseNtpMs, &requests, 1), nullptr),
            WEBRTC_VIDEO_CODEC_OK);
  EXPECT_EQ(passthrough_callback.encoded, 1);

  InitEncoder(passthrough.get());
  ASSERT_EQ(passthrough->Encode(
                MakeEncodedFrame(1, false, kBaseNtpMs + 33, &requests, 2),
                nullptr),
            WEBRTC_VIDEO_CODEC_OK);
  EXPECT_EQ(passthrough_callback.encoded, 1);
  EXPECT_EQ(requests, 1);

  ASSERT_EQ(passthrough->Encode(
                MakeEncodedFrame(2, true, kBaseNtpMs + 66, &requests, 3),
                nullptr),
            WEBRTC_VIDEO_CODEC_OK);
  EXPECT_EQ(passthrough_callback.encoded, 2);
}

}  // namespace
