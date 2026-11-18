#include "clip_recorder.h"

extern "C" {
#include <libavformat/avformat.h>
}

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fcntl.h>
#include <sys/xattr.h>
#include <sys/stat.h>
#include <unistd.h>

using State = ClipRecorder::State;

std::string recordingsDirectory() {
    const char *home = std::getenv("HOME");
    return home && home[0] == '/' ? std::string(home) + "/Movies/Camera Monitor" : "";
}

bool ensureRecordingsDirectory(const std::string &directory) {
    if (directory.empty()) return false;
    std::error_code error;
    std::filesystem::create_directories(std::filesystem::path(directory).parent_path(), error);
    if (error) return false;
    if (mkdir(directory.c_str(), 0700) == 0) return true;
    struct stat info{};
    return lstat(directory.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

namespace {
constexpr char kCheckpointAttribute[] = "com.cameramonitor.checkpoint";
constexpr auto kCheckpointInterval = std::chrono::seconds(1);

std::string safeCameraName(const std::string &name) {
    std::string result;
    for (unsigned char character : name.substr(0, 48)) {
        result += std::isalnum(character) || character == ' ' ||
                          character == '-' || character == '_'
                      ? static_cast<char>(character) : '_';
    }
    return result.find_first_not_of(' ') == std::string::npos ? "Camera" : result;
}
}

void recoverInterruptedClips() {
    const std::string directory = recordingsDirectory();
    if (directory.empty()) return;

    std::error_code error;
    std::filesystem::directory_iterator file(directory, error), end;
    for (; !error && file != end; file.increment(error)) {
        const std::string name = file->path().filename().string();
        if (name.empty() || name.front() != '.' || file->path().extension() != ".part") {
            continue;
        }
        const std::filesystem::path clip = file->path().stem();
        const auto extension = clip.extension();
        if (extension != ".mp4" && extension != ".mkv") continue;

        const int descriptor = ::open(file->path().c_str(),
                                      O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (descriptor < 0) continue;
        struct stat info{};
        off_t checkpoint = 0;
        if (fstat(descriptor, &info) == 0 && S_ISREG(info.st_mode) &&
            info.st_uid == geteuid() && info.st_nlink == 1 &&
            fgetxattr(descriptor, kCheckpointAttribute, &checkpoint, sizeof checkpoint,
                      0, 0) == sizeof checkpoint &&
            checkpoint > 0 && checkpoint <= info.st_size &&
            ftruncate(descriptor, checkpoint) == 0 && fsync(descriptor) == 0) {
            const auto recovered = file->path().parent_path() /
                (clip.stem().string().substr(1) + " - Recovered" + extension.string());
            if (renamex_np(file->path().c_str(), recovered.c_str(), RENAME_EXCL) == 0) {
                fremovexattr(descriptor, kCheckpointAttribute, 0);
            }
        }
        ::close(descriptor);
    }
}

ClipRecorder::ClipRecorder(const std::string &cameraName, const char *variant)
    : name_(safeCameraName(cameraName) + variant), origin_(AV_NOPTS_VALUE), lastDts_(AV_NOPTS_VALUE) {}

ClipRecorder::Status ClipRecorder::status() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return status_;
}

void ClipRecorder::toggle(bool canStart, std::time_t fileTime) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now = Clock::now();
    if (status_.state == State::Starting || status_.state == State::Recording) {
        status_.state = State::Saving;
        status_.changedAt = now;
    } else if (status_.state != State::Saving) {
        const State next = canStart && connected_ ? State::Starting : State::Unavailable;
        status_ = {next, now, {}, 0, fileTime};
    }
}

bool ClipRecorder::open(AVFormatContext &input, AVStream &stream, std::time_t fileTime) {
    const auto codec = stream.codecpar->codec_id;
    mp4_ = codec == AV_CODEC_ID_H264 || codec == AV_CODEC_ID_HEVC;
    const char *format = mp4_ ? "mp4" : "matroska";
    const AVOutputFormat *container = av_guess_format(format, nullptr, nullptr);
    if (!container || avformat_query_codec(container, codec, FF_COMPLIANCE_NORMAL) <= 0) {
        return false;
    }

    const std::string directory = recordingsDirectory();
    if (!ensureRecordingsDirectory(directory)) return false;
    std::tm local{};
    localtime_r(&fileTime, &local);
    char date[32]{};
    std::strftime(date, sizeof date, "%Y-%m-%d %H-%M-%S", &local);
    const std::string base = name_ + " - " + date + " - ";
    const std::string suffix = mp4_ ? ".mp4.part" : ".mkv.part";
    std::string partial = directory + "/." + base + "XXXXXX" + suffix;
    partialDescriptor_ = mkstemps(partial.data(), static_cast<int>(suffix.size()));
    if (partialDescriptor_ < 0) return false;
    partialPath_ = partial;
    const auto clip = std::filesystem::path(partial).filename().stem().string();
    finalPath_ = directory + "/" + clip.substr(1);

    if (avformat_alloc_output_context2(&output_, nullptr, format, nullptr) < 0) return false;
    AVStream *video = avformat_new_stream(output_, nullptr);
    if (!video || avcodec_parameters_copy(video->codecpar, stream.codecpar) < 0) return false;
    video->codecpar->codec_tag = codec == AV_CODEC_ID_HEVC ? MKTAG('h', 'v', 'c', '1') : 0;
    video->time_base = stream.time_base;
    video->avg_frame_rate = av_guess_frame_rate(&input, &stream, nullptr);
    // Use the nominal frame interval when an RTSP packet lacks timestamps.
    const AVRational rate = video->avg_frame_rate.num > 0 ? video->avg_frame_rate
                                                         : AVRational{25, 1};
    frameTicks_ = std::max<int64_t>(1, av_rescale_q(1, av_inv_q(rate), stream.time_base));
    if (avio_open(&output_->pb, partialPath_.c_str(), AVIO_FLAG_WRITE) < 0) return false;
    AVDictionary *options = nullptr;
    // Keep completed fragments and clusters readable without a trailer.
    if (mp4_) {
        av_dict_set(&options, "movflags", "empty_moov+default_base_moof+frag_custom", 0);
    } else {
        av_dict_set(&options, "live", "1", 0);
    }
    const int result = avformat_write_header(output_, &options);
    av_dict_free(&options);
    return result >= 0;
}

bool ClipRecorder::write(Clock::time_point receivedAt, const AVStream &stream,
                         const AVPacket &source) {
    AVPacket *packet = av_packet_clone(&source);
    if (!packet) return false;

    if (!hasVideo_) firstPacketAt_ = receivedAt;
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
        receivedAt - firstPacketAt_).count();
    const int64_t arrival = av_rescale_q(elapsed, AV_TIME_BASE_Q, stream.time_base);
    const int64_t timestamp = packet->dts != AV_NOPTS_VALUE ? packet->dts : packet->pts;
    if (origin_ == AV_NOPTS_VALUE && timestamp != AV_NOPTS_VALUE) origin_ = timestamp - arrival;
    if (packet->duration <= 0) packet->duration = frameTicks_;
    if (timestamp == AV_NOPTS_VALUE) {
        packet->pts = packet->dts = arrival;
    } else {
        if (packet->pts == AV_NOPTS_VALUE) packet->pts = timestamp;
        packet->pts -= origin_;
        if (packet->dts != AV_NOPTS_VALUE || mp4_) packet->dts = timestamp - origin_;
    }

    packet->stream_index = 0;
    packet->pos = -1;
    const AVRational outputTimeBase = output_->streams[0]->time_base;
    av_packet_rescale_ts(packet, stream.time_base, outputTimeBase);

    // RTP can repeat a timestamp, send one late, or omit it. Keep decode time
    // increasing at the muxer's precision and shift presentation by the same amount.
    if (packet->dts != AV_NOPTS_VALUE) {
        const int64_t minimum = lastDts_ == AV_NOPTS_VALUE
            ? 0 : std::max(lastDts_ + 1, checkpointEndDts_);
        if (packet->dts < minimum) {
            packet->pts += minimum - packet->dts;
            packet->dts = minimum;
        }
        if (mp4_ && packet->pts < packet->dts) packet->pts = packet->dts;
        lastDts_ = packet->dts;
        lastDuration_ = packet->duration;
    }
    const int64_t endUs = av_rescale_q(packet->pts + packet->duration, outputTimeBase,
                                       AV_TIME_BASE_Q);

    const int result = av_write_frame(output_, packet);
    av_packet_free(&packet);
    if (result < 0) return false;
    hasVideo_ = true;
    clipEndUs_ = std::max(clipEndUs_, endUs);
    return (recoverable_ && Clock::now() - lastCheckpoint_ < kCheckpointInterval) || checkpoint();
}

bool ClipRecorder::checkpoint() {
    if (av_write_frame(output_, nullptr) < 0) return false;
    avio_flush(output_->pb);
    if (output_->pb->error < 0) return false;

    // Commit the offset only after the muxer and OS have flushed the media.
    // The marker lets recovery ignore a fragment torn by a process exit.
    struct stat info{};
    if (fstat(partialDescriptor_, &info) != 0 || fsync(partialDescriptor_) != 0 ||
        fsetxattr(partialDescriptor_, kCheckpointAttribute, &info.st_size,
                  sizeof info.st_size, 0, 0) != 0) return false;
    lastCheckpoint_ = Clock::now();
    if (mp4_ && lastDts_ != AV_NOPTS_VALUE) checkpointEndDts_ = lastDts_ + lastDuration_;
    recoverable_ = true;
    return true;
}

bool ClipRecorder::close(bool save) {
    bool saved = false;
    if (output_) {
        const bool trailerWritten = save && av_write_trailer(output_) >= 0;
        const int closeResult = output_->pb ? avio_closep(&output_->pb) : 0;
        avformat_free_context(output_);
        output_ = nullptr;
        saved = trailerWritten && closeResult >= 0 && fsync(partialDescriptor_) == 0 &&
                renamex_np(partialPath_.c_str(), finalPath_.c_str(), RENAME_EXCL) == 0;
    }
    if (partialDescriptor_ >= 0) {
        if (saved) fremovexattr(partialDescriptor_, kCheckpointAttribute, 0);
        ::close(partialDescriptor_);
        partialDescriptor_ = -1;
    }
    if (!saved && !recoverable_ && !partialPath_.empty()) unlink(partialPath_.c_str());
    recoverable_ = false;
    lastCheckpoint_ = {};
    partialPath_.clear();
    finalPath_.clear();
    origin_ = lastDts_ = AV_NOPTS_VALUE;
    lastDuration_ = checkpointEndDts_ = 0;
    hasVideo_ = false;
    return saved;
}

void ClipRecorder::complete(State state) {
    std::lock_guard<std::mutex> lock(mutex_);
    status_.state = state;
    status_.changedAt = Clock::now();
    status_.seconds = static_cast<int>((clipEndUs_ + AV_TIME_BASE / 2) / AV_TIME_BASE);
    clipEndUs_ = 0;
}

void ClipRecorder::beginConnection() {
    std::lock_guard<std::mutex> lock(mutex_);
    connected_ = true;
}

void ClipRecorder::endConnection(bool connectionLost) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        connected_ = false;
    }
    finish(connectionLost);
}

void ClipRecorder::process(Clock::time_point packetReceivedAt, AVFormatContext &input,
                           AVStream &stream, const AVPacket &packet) {
    const Status current = status();
    if (current.state == State::Saving) {
        finish(false);
        return;
    }
    if (current.state == State::Starting && !output_) {
        if (packetReceivedAt < current.changedAt || !(packet.flags & AV_PKT_FLAG_KEY)) return;
        if (!open(input, stream, current.fileTime)) {
            close(false);
            complete(State::Failed);
            return;
        }
    }
    if (!output_ || packetReceivedAt < current.changedAt) return;
    if (!write(packetReceivedAt, stream, packet)) {
        close(false);
        complete(State::Failed);
        return;
    }
    if (current.state == State::Starting) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (status_.state == State::Starting) {
            status_.state = State::Recording;
            status_.startedAt = Clock::now();
        }
    }
}

void ClipRecorder::finish(bool connectionLost) {
    const State state = status().state;
    if (state != State::Starting && state != State::Recording && state != State::Saving) return;
    if (!hasVideo_) {
        close(false);
        complete(State::Empty);
        return;
    }
    const bool saved = close(true);
    complete(!saved ? State::Failed :
             connectionLost && state != State::Saving ? State::Interrupted : State::Saved);
}
