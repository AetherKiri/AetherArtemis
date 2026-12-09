#include "ArtemisVideoEngine.h"

#include "OpenALDeviceFollower.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <deque>
#include <limits>
#include <memory>
#include <unordered_map>
#include <utility>

#include <AL/al.h>
#include <AL/alc.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace aetherinternal::artemis::runtime {
namespace {

const script::Value* Attribute(const script::RuntimeTag& tag,
                               const char* name) {
  const auto found = tag.attributes.find(name);
  return found != tag.attributes.end() ? &found->second : nullptr;
}

std::string StringAttribute(const script::RuntimeTag& tag, const char* name,
                            const std::string& fallback = {}) {
  const auto* value = Attribute(tag, name);
  return value != nullptr ? value->ToString() : fallback;
}

bool BooleanAttribute(const script::RuntimeTag& tag, const char* name,
                      bool fallback = false) {
  const auto* value = Attribute(tag, name);
  return value != nullptr ? value->ToBoolean() : fallback;
}

std::string NormalizePath(std::string path) {
  std::replace(path.begin(), path.end(), '\\', '/');
  while (path.rfind("./", 0) == 0) path.erase(0, 2);
  return path;
}

std::string FfmpegError(int code) {
  std::array<char, AV_ERROR_MAX_STRING_SIZE> buffer{};
  av_strerror(code, buffer.data(), buffer.size());
  return buffer.data();
}

}  // namespace

class ArtemisVideoEngine::Backend {
 public:
  explicit Backend(storage::ArtemisVfs* vfs) : vfs_(vfs) {
#if LIBAVFORMAT_VERSION_MAJOR < 58
    static bool registered = false;
    if (!registered) {
      av_register_all();
      registered = true;
    }
#endif
    previous_audio_context_ = alcGetCurrentContext();
    audio_device_ = alcOpenDevice(nullptr);
    if (audio_device_ != nullptr) {
      audio_context_ = alcCreateContext(audio_device_, nullptr);
    }
    if (audio_context_ != nullptr &&
        alcMakeContextCurrent(audio_context_) == ALC_TRUE) {
      audio_available_ = true;
      aether_openal_track_device(audio_device_);
      alDistanceModel(AL_NONE);
    }
  }

  ~Backend() {
    Clear();
    if (audio_context_ != nullptr) {
      alcMakeContextCurrent(previous_audio_context_);
      alcDestroyContext(audio_context_);
    }
    if (audio_device_ != nullptr) {
      aether_openal_untrack_device(audio_device_);
      alcCloseDevice(audio_device_);
    }
  }

  bool Play(const script::RuntimeTag& tag, std::string* error) {
    if (error != nullptr) error->clear();
    const std::string requested = StringAttribute(tag, "file");
    const std::string path = ResolveFile(requested);
    if (path.empty()) {
      if (error != nullptr) *error = "Artemis video was not found: " + requested;
      return false;
    }
    auto stream = std::make_unique<Stream>();
    stream->owner = this;
    stream->file = path;
    stream->fullscreen = Attribute(tag, "id") == nullptr;
    stream->id = stream->fullscreen ? kFullscreenId
                                    : StringAttribute(tag, "id", "0");
    stream->loop = BooleanAttribute(tag, "loop");
    stream->skippable = BooleanAttribute(tag, "skip");
    if (!OpenStream(stream.get(), error)) return false;
    const std::string mask_file = ResolveMaskFile(path);
    if (!mask_file.empty()) {
      stream->mask = std::make_unique<Stream>();
      stream->mask->owner = this;
      stream->mask->id = stream->id + ".__mask";
      stream->mask->file = mask_file;
      stream->mask->loop = stream->loop;
      stream->mask->mask_only = true;
      if (!OpenStream(stream->mask.get(), error)) return false;
      // Artemis mask videos carry luma only. Ignore any accidental audio
      // stream so the mask can never create or gate an audio queue.
      if (stream->mask->resampler != nullptr) {
        swr_free(&stream->mask->resampler);
      }
      if (stream->mask->audio_codec != nullptr) {
        avcodec_free_context(&stream->mask->audio_codec);
      }
      stream->mask->audio_stream = -1;
      stream->mask->audio_decoder_eof = true;
    }
    ActivateAudio();
    if (audio_available_ && stream->audio_codec != nullptr) {
      alGenSources(1, &stream->audio_source);
      alSourcef(stream->audio_source, AL_GAIN,
                static_cast<ALfloat>(volume_ / 1000.0));
      alSourcei(stream->audio_source, AL_LOOPING, AL_FALSE);
      alSource3f(stream->audio_source, AL_POSITION, 0.0f, 0.0f, 0.0f);
    }
    // Decode enough data to expose the first frame immediately and avoid an
    // audible underrun on the first runtime tick.
    if (stream->mask) {
      Pump(stream->mask.get(), 1024);
      PresentFrames(stream->mask.get());
    }
    Pump(stream.get(), 1024);
    PresentFrames(stream.get());
    StartAudio(stream.get());
    if (const auto old = streams_.find(stream->id); old != streams_.end()) {
      ReleaseAudio(old->second.get());
      streams_.erase(old);
    }
    streams_[stream->id] = std::move(stream);
    return true;
  }

  void Update(uint32_t delta_ms) {
    ActivateAudio();
    aether_openal_poll_device(audio_device_);
    for (auto iterator = streams_.begin(); iterator != streams_.end();) {
      Stream* stream = iterator->second.get();
      DrainProcessedAudio(stream);
      if (!paused_) stream->playback_ms += delta_ms;
      if (stream->mask) {
        stream->mask->playback_ms = stream->playback_ms;
        Pump(stream->mask.get(), 512);
        PresentFrames(stream->mask.get());
      }
      Pump(stream, 512);
      PresentFrames(stream);
      StartAudio(stream);
      if (stream->force_finish || IsFinished(*stream)) {
        if (stream->loop && !stream->force_finish && Restart(stream)) {
          ++iterator;
          continue;
        }
        ArtemisVideoFinish finish;
        finish.id = stream->fullscreen ? std::string() : stream->id;
        finish.fullscreen = stream->fullscreen;
        finished_.push_back(std::move(finish));
        ReleaseAudio(stream);
        iterator = streams_.erase(iterator);
      } else {
        ++iterator;
      }
    }
  }

  void Pause() {
    paused_ = true;
    ActivateAudio();
    for (auto& item : streams_) {
      if (item.second->audio_source != 0) {
        alSourcePause(item.second->audio_source);
      }
    }
  }

  void Resume() {
    paused_ = false;
    ActivateAudio();
    for (auto& item : streams_) StartAudio(item.second.get());
  }

  void SetVolume(double volume) {
    volume = std::clamp(volume, 0.0, 1000.0);
    if (volume_ == volume) return;
    volume_ = volume;
    ActivateAudio();
    for (auto& item : streams_) {
      if (item.second->audio_source != 0) {
        alSourcef(item.second->audio_source, AL_GAIN,
                  static_cast<ALfloat>(volume_ / 1000.0));
      }
    }
  }

  void Clear() {
    ActivateAudio();
    for (auto& item : streams_) ReleaseAudio(item.second.get());
    streams_.clear();
    frames_.clear();
    finished_.clear();
  }

  void StopTree(const std::string& id) {
    const auto descendant = [&](const std::string& value) {
      return value == id ||
             (value.size() > id.size() &&
              value.compare(0, id.size(), id) == 0 &&
              value[id.size()] == '.');
    };
    for (auto iterator = streams_.begin(); iterator != streams_.end();) {
      if (!descendant(iterator->first)) {
        ++iterator;
        continue;
      }
      ReleaseAudio(iterator->second.get());
      iterator = streams_.erase(iterator);
    }
    // Play exposes the first decoded frame immediately. During save-state
    // replay a later lydel can stop that stream before the runtime drains the
    // update queue. Native CVideoPlayer destruction drops the pending frame;
    // retaining it here resurrects the deleted layer on the next tick.
    frames_.erase(
        std::remove_if(frames_.begin(), frames_.end(),
                       [&](const ArtemisVideoFrameUpdate& frame) {
                         return descendant(frame.id);
                       }),
        frames_.end());
    finished_.erase(
        std::remove_if(finished_.begin(), finished_.end(),
                       [&](const ArtemisVideoFinish& finish) {
                         return descendant(finish.id);
                       }),
        finished_.end());
  }

  void RenameTree(const std::string& id, const std::string& to) {
    if (id.empty() || to.empty() || id == to) return;
    const auto descendant = [&](const std::string& value) {
      return value == id ||
             (value.size() > id.size() && value.compare(0, id.size(), id) == 0 &&
              value[id.size()] == '.');
    };
    const auto renamed = [&](const std::string& value) {
      return descendant(value) ? to + value.substr(id.size()) : value;
    };
    std::vector<std::pair<std::string, std::unique_ptr<Stream>>> moved;
    for (auto iterator = streams_.begin(); iterator != streams_.end();) {
      if (!descendant(iterator->first)) {
        ++iterator;
        continue;
      }
      std::string next = renamed(iterator->first);
      std::unique_ptr<Stream> stream = std::move(iterator->second);
      iterator = streams_.erase(iterator);
      stream->id = next;
      if (stream->mask) stream->mask->id = next + ".__mask";
      moved.emplace_back(std::move(next), std::move(stream));
    }
    for (auto& item : moved) {
      streams_.insert_or_assign(std::move(item.first), std::move(item.second));
    }
    for (ArtemisVideoFrameUpdate& frame : frames_) frame.id = renamed(frame.id);
    for (ArtemisVideoFinish& finish : finished_) finish.id = renamed(finish.id);
  }

  bool IsPlaying(const std::string& id) const {
    return streams_.find(id) != streams_.end();
  }

  bool HasFullscreenVideo() const {
    return streams_.find(kFullscreenId) != streams_.end();
  }

  bool FullscreenVideoSkippable() const {
    const auto found = streams_.find(kFullscreenId);
    return found != streams_.end() && found->second->skippable;
  }

  void SkipFullscreenVideo() {
    const auto found = streams_.find(kFullscreenId);
    if (found != streams_.end() && found->second->skippable) {
      found->second->force_finish = true;
    }
  }

  std::vector<ArtemisVideoFrameUpdate> DrainFrameUpdates() {
    std::vector<ArtemisVideoFrameUpdate> result;
    result.swap(frames_);
    return result;
  }

  std::vector<ArtemisVideoFinish> DrainFinishedVideos() {
    std::vector<ArtemisVideoFinish> result;
    result.swap(finished_);
    return result;
  }

 private:
  static constexpr const char* kFullscreenId = "__artemis_fullscreen_video__";
  static constexpr int kAudioRate = 48000;
  static constexpr int kAudioChannels = 2;
  // The native IVideoLayer keeps a short decode queue and promotes only the
  // newest frame at or before the media clock.  Keeping half a second of
  // already-converted 1920x1080 RGBA frames costs hundreds of megabytes,
  // especially for Artemis' paired _m.ogv mask stream.
  static constexpr uint64_t kDecodeAheadMs = 100;

  struct QueuedFrame {
    int64_t pts_ms = 0;
    std::shared_ptr<RgbaImage> image;
  };

  struct QueuedAudio {
    ALuint buffer = 0;
    uint32_t duration_ms = 0;
  };

  struct Stream {
    Backend* owner = nullptr;
    std::string id;
    std::string file;
    bool fullscreen = false;
    bool loop = false;
    bool skippable = false;
    bool force_finish = false;
    bool input_eof = false;
    bool video_decoder_eof = false;
    bool audio_decoder_eof = false;
    bool audio_started = false;
    bool mask_only = false;
    std::unique_ptr<storage::VfsStream> input;
    AVIOContext* io = nullptr;
    AVFormatContext* format = nullptr;
    AVCodecContext* video_codec = nullptr;
    AVCodecContext* audio_codec = nullptr;
    AVFrame* decode_frame = nullptr;
    SwsContext* scaler = nullptr;
    SwrContext* resampler = nullptr;
    int video_stream = -1;
    int audio_stream = -1;
    int64_t first_video_pts_ms = AV_NOPTS_VALUE;
    int64_t next_video_pts_ms = 0;
    uint64_t playback_ms = 0;
    uint64_t decoded_audio_ms = 0;
    uint64_t queued_audio_ms = 0;
    std::deque<QueuedFrame> video_frames;
    std::shared_ptr<RgbaImage> current_frame;
    bool current_frame_dirty = false;
    std::unique_ptr<Stream> mask;
    ALuint audio_source = 0;
    std::deque<QueuedAudio> audio_buffers;

    ~Stream() {
      if (resampler != nullptr) swr_free(&resampler);
      if (scaler != nullptr) sws_freeContext(scaler);
      if (decode_frame != nullptr) av_frame_free(&decode_frame);
      if (video_codec != nullptr) avcodec_free_context(&video_codec);
      if (audio_codec != nullptr) avcodec_free_context(&audio_codec);
      if (format != nullptr) avformat_close_input(&format);
      if (io != nullptr) {
        av_freep(&io->buffer);
        av_free(io);
        io = nullptr;
      }
    }
  };

  static int ReadPacket(void* opaque, uint8_t* output, int requested) {
    Stream* stream = static_cast<Stream*>(opaque);
    if (stream == nullptr || stream->input == nullptr || requested <= 0) {
      return AVERROR(EINVAL);
    }
    size_t bytes_read = 0;
    if (!stream->input->Read(output, static_cast<size_t>(requested),
                             &bytes_read, nullptr)) {
      return AVERROR(EIO);
    }
    return bytes_read == 0 ? AVERROR_EOF : static_cast<int>(bytes_read);
  }

  static int64_t Seek(void* opaque, int64_t offset, int whence) {
    Stream* stream = static_cast<Stream*>(opaque);
    if (stream == nullptr || stream->input == nullptr) return AVERROR(EINVAL);
    if ((whence & AVSEEK_SIZE) != 0) {
      return stream->input->size() <= static_cast<uint64_t>(INT64_MAX)
                 ? static_cast<int64_t>(stream->input->size())
                 : AVERROR(EOVERFLOW);
    }
    const int origin_value = whence & ~AVSEEK_FORCE;
    storage::PfSeekOrigin origin = storage::PfSeekOrigin::kBegin;
    if (origin_value == SEEK_CUR) origin = storage::PfSeekOrigin::kCurrent;
    else if (origin_value == SEEK_END) origin = storage::PfSeekOrigin::kEnd;
    else if (origin_value != SEEK_SET) return AVERROR(EINVAL);
    if (!stream->input->Seek(offset, origin, nullptr) ||
        stream->input->position() > static_cast<uint64_t>(INT64_MAX)) {
      return AVERROR(EIO);
    }
    return static_cast<int64_t>(stream->input->position());
  }

  std::string ResolveFile(const std::string& requested) const {
    if (vfs_ == nullptr || requested.empty()) return {};
    const std::string normalized = NormalizePath(requested);
    const std::array<std::string, 5> candidates = {
        normalized, normalized + ".ogv", normalized + ".mja",
        normalized + ".mpg", normalized + ".mp4"};
    for (const auto& candidate : candidates) {
      if (vfs_->Exists(candidate)) return candidate;
    }
    // Ports may retain a desktop movie filename in the script while shipping
    // the same movie transcoded to MP4/OGV. Prefer the exact authored file;
    // only substitute a known media extension when that file is absent.
    const size_t dot = normalized.find_last_of('.');
    const size_t slash = normalized.find_last_of('/');
    if (dot != std::string::npos &&
        (slash == std::string::npos || dot > slash)) {
      std::string extension = normalized.substr(dot);
      std::transform(extension.begin(), extension.end(), extension.begin(),
                     [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      for (const char* known : {".wmv", ".avi", ".mpg", ".mpeg", ".mp4", ".ogv", ".mja"}) {
        if (extension != known) continue;
        for (const char* replacement : {".mp4", ".ogv", ".mja", ".mpg"}) {
          const std::string candidate = normalized.substr(0, dot) + replacement;
          if (vfs_->Exists(candidate)) return candidate;
        }
        break;
      }
    }
    return {};
  }

  std::string ResolveMaskFile(const std::string& file) const {
    if (vfs_ == nullptr || file.size() < 4u) return {};
    std::string lower = file;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char value) {
                     return static_cast<char>(std::tolower(value));
                   });
    if (lower.size() >= 6u &&
        lower.compare(lower.size() - 6u, 6u, "_m.ogv") == 0) {
      return {};
    }
    const size_t extension = file.rfind('.');
    if (extension == std::string::npos) return {};
    const std::string candidate = file.substr(0, extension) + "_m.ogv";
    return vfs_->Exists(candidate) ? candidate : std::string();
  }

  bool OpenDecoder(AVFormatContext* format, int index,
                   AVCodecContext** output, std::string* error) {
    AVStream* stream = format->streams[index];
    const AVCodec* decoder = avcodec_find_decoder(stream->codecpar->codec_id);
    if (decoder == nullptr) {
      if (error != nullptr) *error = "FFmpeg decoder is unavailable";
      return false;
    }
    AVCodecContext* codec = avcodec_alloc_context3(decoder);
    if (codec == nullptr) {
      if (error != nullptr) *error = "unable to allocate FFmpeg decoder";
      return false;
    }
    int result = avcodec_parameters_to_context(codec, stream->codecpar);
    if (result >= 0) result = avcodec_open2(codec, decoder, nullptr);
    if (result < 0) {
      if (error != nullptr) *error = "unable to open FFmpeg decoder: " + FfmpegError(result);
      avcodec_free_context(&codec);
      return false;
    }
    *output = codec;
    return true;
  }

  bool OpenStream(Stream* stream, std::string* error) {
    stream->input = vfs_->Open(stream->file, nullptr);
    if (!stream->input) {
      if (error != nullptr) *error = "unable to open Artemis video: " + stream->file;
      return false;
    }
    constexpr int kIoBufferSize = 64 * 1024;
    auto* io_buffer = static_cast<unsigned char*>(av_malloc(kIoBufferSize));
    if (io_buffer == nullptr) {
      if (error != nullptr) *error = "unable to allocate FFmpeg I/O buffer";
      return false;
    }
    stream->io = avio_alloc_context(io_buffer, kIoBufferSize, 0, stream,
                                    &ReadPacket, nullptr, &Seek);
    if (stream->io == nullptr) {
      av_free(io_buffer);
      if (error != nullptr) *error = "unable to allocate FFmpeg I/O context";
      return false;
    }
    stream->format = avformat_alloc_context();
    if (stream->format == nullptr) {
      if (error != nullptr) *error = "unable to allocate FFmpeg format context";
      return false;
    }
    stream->format->pb = stream->io;
    stream->format->flags |= AVFMT_FLAG_CUSTOM_IO;
    int result = avformat_open_input(&stream->format, nullptr, nullptr, nullptr);
    if (result >= 0) result = avformat_find_stream_info(stream->format, nullptr);
    if (result < 0) {
      if (error != nullptr) *error = "unable to parse Artemis video: " + FfmpegError(result);
      return false;
    }
    for (unsigned index = 0; index < stream->format->nb_streams; ++index) {
      const auto type = stream->format->streams[index]->codecpar->codec_type;
      if (type == AVMEDIA_TYPE_VIDEO && stream->video_stream < 0) {
        stream->video_stream = static_cast<int>(index);
      } else if (type == AVMEDIA_TYPE_AUDIO && stream->audio_stream < 0) {
        stream->audio_stream = static_cast<int>(index);
      }
    }
    if (stream->video_stream < 0 ||
        !OpenDecoder(stream->format, stream->video_stream,
                     &stream->video_codec, error)) {
      if (error != nullptr && error->empty()) *error = "Artemis video has no video stream";
      return false;
    }
    if (stream->audio_stream >= 0 &&
        !OpenDecoder(stream->format, stream->audio_stream,
                     &stream->audio_codec, error)) {
      return false;
    }
    stream->decode_frame = av_frame_alloc();
    if (stream->decode_frame == nullptr) {
      if (error != nullptr) *error = "unable to allocate FFmpeg frame";
      return false;
    }
    stream->scaler = sws_getContext(
        stream->video_codec->width, stream->video_codec->height,
        stream->video_codec->pix_fmt, stream->video_codec->width,
        stream->video_codec->height, AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr,
        nullptr, nullptr);
    if (stream->scaler == nullptr) {
      if (error != nullptr) *error = "unable to create FFmpeg RGBA scaler";
      return false;
    }
    if (stream->audio_codec != nullptr) {
#if LIBAVUTIL_VERSION_MAJOR >= 57
      AVChannelLayout output_layout = AV_CHANNEL_LAYOUT_STEREO;
      AVChannelLayout fallback_input_layout{};
      const AVChannelLayout* input_layout =
          &stream->audio_codec->ch_layout;
      if (!av_channel_layout_check(input_layout)) {
        const int channels =
            std::max(1, stream->audio_codec->ch_layout.nb_channels);
        av_channel_layout_default(&fallback_input_layout, channels);
        input_layout = &fallback_input_layout;
      }
      const int allocation_result = swr_alloc_set_opts2(
          &stream->resampler, &output_layout, AV_SAMPLE_FMT_S16, kAudioRate,
          input_layout, stream->audio_codec->sample_fmt,
          stream->audio_codec->sample_rate, 0, nullptr);
      av_channel_layout_uninit(&fallback_input_layout);
      if (allocation_result < 0) stream->resampler = nullptr;
#else
      int64_t input_layout = stream->audio_codec->channel_layout;
      if (input_layout == 0) {
        input_layout = av_get_default_channel_layout(stream->audio_codec->channels);
      }
      stream->resampler = swr_alloc_set_opts(
          nullptr, AV_CH_LAYOUT_STEREO, AV_SAMPLE_FMT_S16, kAudioRate,
          input_layout, stream->audio_codec->sample_fmt,
          stream->audio_codec->sample_rate, 0, nullptr);
#endif
      if (stream->resampler == nullptr || swr_init(stream->resampler) < 0) {
        if (error != nullptr) *error = "unable to create FFmpeg audio resampler";
        return false;
      }
    }
    return true;
  }

  int64_t FrameTimestampMs(Stream* stream, AVFrame* frame) {
    int64_t pts = frame->best_effort_timestamp;
    int64_t milliseconds = AV_NOPTS_VALUE;
    if (pts != AV_NOPTS_VALUE) {
      milliseconds = av_rescale_q(
          pts, stream->format->streams[stream->video_stream]->time_base,
          AVRational{1, 1000});
    }
    if (milliseconds == AV_NOPTS_VALUE) milliseconds = stream->next_video_pts_ms;
    if (stream->first_video_pts_ms == AV_NOPTS_VALUE) {
      stream->first_video_pts_ms = milliseconds;
    }
    milliseconds = std::max<int64_t>(0, milliseconds - stream->first_video_pts_ms);
    AVRational frame_rate = av_guess_frame_rate(
        stream->format, stream->format->streams[stream->video_stream], frame);
    const int64_t duration = frame_rate.num > 0 && frame_rate.den > 0
                                 ? av_rescale_q(1, av_inv_q(frame_rate),
                                                AVRational{1, 1000})
                                 : 33;
    stream->next_video_pts_ms = milliseconds + std::max<int64_t>(1, duration);
    return milliseconds;
  }

  void ReceiveVideo(Stream* stream) {
    while (true) {
      const int result = avcodec_receive_frame(stream->video_codec,
                                               stream->decode_frame);
      if (result == AVERROR(EAGAIN)) return;
      if (result == AVERROR_EOF) {
        stream->video_decoder_eof = true;
        return;
      }
      if (result < 0) {
        stream->video_decoder_eof = true;
        return;
      }
      auto image = std::make_shared<RgbaImage>();
      image->width = static_cast<uint32_t>(stream->video_codec->width);
      image->height = static_cast<uint32_t>(stream->video_codec->height);
      image->pixels.resize(static_cast<size_t>(image->width) * image->height * 4u);
      uint8_t* destination[] = {image->pixels.data(), nullptr, nullptr, nullptr};
      int strides[] = {static_cast<int>(image->width * 4u), 0, 0, 0};
      sws_scale(stream->scaler, stream->decode_frame->data,
                stream->decode_frame->linesize, 0,
                stream->video_codec->height, destination, strides);
      const int64_t pts_ms = FrameTimestampMs(stream, stream->decode_frame);
      if (pts_ms <= static_cast<int64_t>(stream->playback_ms)) {
        // A large engine_tick delta may advance over many frames at once.
        // Native presentation coalesces them to the latest due texture; do
        // the same instead of retaining every obsolete RGBA conversion until
        // PresentFrames runs.
        stream->current_frame = std::move(image);
        stream->current_frame_dirty = true;
      } else {
        stream->video_frames.push_back({pts_ms, std::move(image)});
      }
      av_frame_unref(stream->decode_frame);
    }
  }

  void QueueAudio(Stream* stream, const int16_t* samples, int sample_count) {
    if (sample_count <= 0) return;
    const uint32_t duration = static_cast<uint32_t>(
        std::max<int64_t>(1, static_cast<int64_t>(sample_count) * 1000 /
                                kAudioRate));
    stream->decoded_audio_ms += duration;
    if (!audio_available_ || stream->audio_source == 0) return;
    ActivateAudio();
    ALuint buffer = 0;
    alGenBuffers(1, &buffer);
    alBufferData(buffer, AL_FORMAT_STEREO16, samples,
                 sample_count * kAudioChannels * static_cast<int>(sizeof(int16_t)),
                 kAudioRate);
    alSourceQueueBuffers(stream->audio_source, 1, &buffer);
    stream->audio_buffers.push_back({buffer, duration});
    stream->queued_audio_ms += duration;
  }

  void ReceiveAudio(Stream* stream) {
    while (true) {
      const int result = avcodec_receive_frame(stream->audio_codec,
                                               stream->decode_frame);
      if (result == AVERROR(EAGAIN)) return;
      if (result == AVERROR_EOF) {
        stream->audio_decoder_eof = true;
        return;
      }
      if (result < 0) {
        stream->audio_decoder_eof = true;
        return;
      }
      const int capacity = static_cast<int>(av_rescale_rnd(
          swr_get_delay(stream->resampler, stream->audio_codec->sample_rate) +
              stream->decode_frame->nb_samples,
          kAudioRate, stream->audio_codec->sample_rate, AV_ROUND_UP));
      std::vector<int16_t> samples(static_cast<size_t>(capacity) * kAudioChannels);
      uint8_t* output[] = {reinterpret_cast<uint8_t*>(samples.data())};
      const int converted = swr_convert(
          stream->resampler, output, capacity,
          const_cast<const uint8_t**>(stream->decode_frame->extended_data),
          stream->decode_frame->nb_samples);
      if (converted > 0) QueueAudio(stream, samples.data(), converted);
      av_frame_unref(stream->decode_frame);
    }
  }

  bool BuffersReady(const Stream& stream) const {
    const bool video_ready = stream.video_decoder_eof ||
         (!stream.video_frames.empty() &&
         stream.video_frames.back().pts_ms >=
             static_cast<int64_t>(stream.playback_ms + kDecodeAheadMs));
    const bool audio_ready = stream.audio_codec == nullptr ||
                             stream.audio_decoder_eof ||
                             stream.decoded_audio_ms >=
                                 stream.playback_ms + kDecodeAheadMs;
    return video_ready && audio_ready;
  }

  void Pump(Stream* stream, size_t packet_budget) {
    size_t packets = 0;
    while (!BuffersReady(*stream) && !stream->input_eof &&
           packets++ < packet_budget) {
      AVPacket packet{};
#if LIBAVCODEC_VERSION_MAJOR < 59
      av_init_packet(&packet);
#endif
      packet.data = nullptr;
      packet.size = 0;
      const int read = av_read_frame(stream->format, &packet);
      if (read < 0) {
        stream->input_eof = true;
        avcodec_send_packet(stream->video_codec, nullptr);
        ReceiveVideo(stream);
        if (stream->audio_codec != nullptr) {
          avcodec_send_packet(stream->audio_codec, nullptr);
          ReceiveAudio(stream);
        } else {
          stream->audio_decoder_eof = true;
        }
        av_packet_unref(&packet);
        break;
      }
      if (packet.stream_index == stream->video_stream) {
        if (avcodec_send_packet(stream->video_codec, &packet) >= 0) {
          ReceiveVideo(stream);
        }
      } else if (packet.stream_index == stream->audio_stream &&
                 stream->audio_codec != nullptr) {
        if (avcodec_send_packet(stream->audio_codec, &packet) >= 0) {
          ReceiveAudio(stream);
        }
      }
      av_packet_unref(&packet);
    }
  }

  void PresentFrames(Stream* stream) {
    std::shared_ptr<RgbaImage> newest;
    while (!stream->video_frames.empty() &&
           stream->video_frames.front().pts_ms <=
               static_cast<int64_t>(stream->playback_ms)) {
      newest = std::move(stream->video_frames.front().image);
      stream->video_frames.pop_front();
    }
    if (newest) {
      stream->current_frame = std::move(newest);
      stream->current_frame_dirty = true;
    }
    if (!stream->current_frame_dirty || !stream->current_frame) return;
    if (stream->mask_only) {
      stream->current_frame_dirty = false;
      return;
    }
    if (stream->mask && stream->mask->current_frame) {
      ApplyMask(stream->current_frame.get(), *stream->mask->current_frame);
    }
    frames_.push_back(
        {stream->id, stream->current_frame, stream->fullscreen});
    stream->current_frame_dirty = false;
  }

  static void ApplyMask(RgbaImage* image, const RgbaImage& mask_source) {
    if (image == nullptr || !image->valid() || !mask_source.valid()) return;
    RgbaImage resized_mask;
    const RgbaImage* mask = &mask_source;
    if (mask_source.width != image->width ||
        mask_source.height != image->height) {
      resized_mask = ResampleMask(mask_source, image->width, image->height);
      mask = &resized_mask;
    }
    for (size_t offset = 0; offset < image->pixels.size(); offset += 4u) {
      const unsigned luma = mask->pixels[offset] * 77u +
                            mask->pixels[offset + 1u] * 150u +
                            mask->pixels[offset + 2u] * 29u;
      const uint8_t alpha = static_cast<uint8_t>(luma >> 8u);
      image->pixels[offset + 3u] = static_cast<uint8_t>(
          static_cast<unsigned>(image->pixels[offset + 3u]) * alpha / 255u);
    }
  }

  static RgbaImage ResampleMask(const RgbaImage& source, uint32_t width,
                                uint32_t height) {
    RgbaImage result;
    result.width = width;
    result.height = height;
    result.pixels.resize(static_cast<size_t>(width) * height * 4u);
    for (uint32_t y = 0; y < height; ++y) {
      const uint32_t source_y = std::min<uint32_t>(
          source.height - 1u,
          static_cast<uint32_t>(static_cast<uint64_t>(y) * source.height /
                                height));
      for (uint32_t x = 0; x < width; ++x) {
        const uint32_t source_x = std::min<uint32_t>(
            source.width - 1u,
            static_cast<uint32_t>(static_cast<uint64_t>(x) * source.width /
                                  width));
        std::copy_n(
            source.pixels.data() +
                (static_cast<size_t>(source_y) * source.width + source_x) * 4u,
            4u,
            result.pixels.data() +
                (static_cast<size_t>(y) * width + x) * 4u);
      }
    }
    return result;
  }

  void ActivateAudio() const {
    if (audio_context_ != nullptr && alcGetCurrentContext() != audio_context_) {
      alcMakeContextCurrent(audio_context_);
    }
  }

  void StartAudio(Stream* stream) {
    if (paused_ || !audio_available_ || stream->audio_source == 0 ||
        stream->audio_buffers.empty()) {
      return;
    }
    ActivateAudio();
    ALint state = AL_STOPPED;
    alGetSourcei(stream->audio_source, AL_SOURCE_STATE, &state);
    if (state != AL_PLAYING) alSourcePlay(stream->audio_source);
    stream->audio_started = true;
  }

  void DrainProcessedAudio(Stream* stream) {
    if (!audio_available_ || stream->audio_source == 0) return;
    ActivateAudio();
    ALint processed = 0;
    alGetSourcei(stream->audio_source, AL_BUFFERS_PROCESSED, &processed);
    while (processed-- > 0 && !stream->audio_buffers.empty()) {
      ALuint buffer = 0;
      alSourceUnqueueBuffers(stream->audio_source, 1, &buffer);
      stream->queued_audio_ms -= std::min<uint64_t>(
          stream->queued_audio_ms, stream->audio_buffers.front().duration_ms);
      stream->audio_buffers.pop_front();
      alDeleteBuffers(1, &buffer);
    }
  }

  void ReleaseAudio(Stream* stream) {
    if (stream->audio_source == 0) return;
    ActivateAudio();
    alSourceStop(stream->audio_source);
    ALint queued = 0;
    alGetSourcei(stream->audio_source, AL_BUFFERS_QUEUED, &queued);
    while (queued-- > 0) {
      ALuint buffer = 0;
      alSourceUnqueueBuffers(stream->audio_source, 1, &buffer);
      alDeleteBuffers(1, &buffer);
    }
    alDeleteSources(1, &stream->audio_source);
    stream->audio_source = 0;
    stream->audio_buffers.clear();
    stream->queued_audio_ms = 0;
  }

  bool IsFinished(const Stream& stream) const {
    if (!stream.input_eof || !stream.video_decoder_eof ||
        !stream.video_frames.empty()) {
      return false;
    }
    if (stream.audio_codec == nullptr) {
      return true;
    }
    // Runtime timing is driven by engine_tick's delta, while OpenAL consumes
    // buffers on wall time. Native Artemis also completes video from its media
    // clock; gating on AL_BUFFERS_PROCESSED deadlocks fast/headless callers.
    return stream.audio_decoder_eof &&
           stream.playback_ms >= stream.decoded_audio_ms;
  }

  bool Restart(Stream* stream) {
    ReleaseAudio(stream);
    if (av_seek_frame(stream->format, -1, 0, AVSEEK_FLAG_BACKWARD) < 0) {
      return false;
    }
    avcodec_flush_buffers(stream->video_codec);
    if (stream->audio_codec != nullptr) avcodec_flush_buffers(stream->audio_codec);
    if (stream->resampler != nullptr) {
      swr_close(stream->resampler);
      swr_init(stream->resampler);
    }
    stream->input_eof = false;
    stream->video_decoder_eof = false;
    stream->audio_decoder_eof = stream->audio_codec == nullptr;
    stream->first_video_pts_ms = AV_NOPTS_VALUE;
    stream->next_video_pts_ms = 0;
    stream->playback_ms = 0;
    stream->decoded_audio_ms = 0;
    stream->force_finish = false;
    stream->current_frame.reset();
    stream->current_frame_dirty = false;
    if (stream->mask && !Restart(stream->mask.get())) return false;
    if (audio_available_ && stream->audio_codec != nullptr) {
      alGenSources(1, &stream->audio_source);
      alSourcef(stream->audio_source, AL_GAIN,
                static_cast<ALfloat>(volume_ / 1000.0));
    }
    Pump(stream, 1024);
    PresentFrames(stream);
    StartAudio(stream);
    return true;
  }

  storage::ArtemisVfs* vfs_ = nullptr;
  std::unordered_map<std::string, std::unique_ptr<Stream>> streams_;
  std::vector<ArtemisVideoFrameUpdate> frames_;
  std::vector<ArtemisVideoFinish> finished_;
  ALCdevice* audio_device_ = nullptr;
  ALCcontext* audio_context_ = nullptr;
  ALCcontext* previous_audio_context_ = nullptr;
  bool audio_available_ = false;
  bool paused_ = false;
  double volume_ = 1000.0;
};

ArtemisVideoEngine::ArtemisVideoEngine(storage::ArtemisVfs* vfs)
    : backend_(std::make_unique<Backend>(vfs)) {}

ArtemisVideoEngine::~ArtemisVideoEngine() = default;

bool ArtemisVideoEngine::Play(const script::RuntimeTag& tag,
                              std::string* error) {
  return backend_->Play(tag, error);
}

void ArtemisVideoEngine::Update(uint32_t delta_ms) { backend_->Update(delta_ms); }
void ArtemisVideoEngine::Pause() { backend_->Pause(); }
void ArtemisVideoEngine::Resume() { backend_->Resume(); }
void ArtemisVideoEngine::SetVolume(double volume) {
  backend_->SetVolume(volume);
}
void ArtemisVideoEngine::Clear() { backend_->Clear(); }
void ArtemisVideoEngine::StopTree(const std::string& id) {
  backend_->StopTree(id);
}

void ArtemisVideoEngine::RenameTree(const std::string& id,
                                    const std::string& to) {
  backend_->RenameTree(id, to);
}
bool ArtemisVideoEngine::IsPlaying(const std::string& id) const {
  return backend_->IsPlaying(id);
}
bool ArtemisVideoEngine::HasFullscreenVideo() const {
  return backend_->HasFullscreenVideo();
}
bool ArtemisVideoEngine::FullscreenVideoSkippable() const {
  return backend_->FullscreenVideoSkippable();
}
void ArtemisVideoEngine::SkipFullscreenVideo() {
  backend_->SkipFullscreenVideo();
}
std::vector<ArtemisVideoFrameUpdate> ArtemisVideoEngine::DrainFrameUpdates() {
  return backend_->DrainFrameUpdates();
}
std::vector<ArtemisVideoFinish> ArtemisVideoEngine::DrainFinishedVideos() {
  return backend_->DrainFinishedVideos();
}

}  // namespace aetherinternal::artemis::runtime
