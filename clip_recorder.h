#ifndef CAMERA_MONITOR_CLIP_RECORDER_H
#define CAMERA_MONITOR_CLIP_RECORDER_H

#include <chrono>
#include <cstdint>
#include <ctime>
#include <mutex>
#include <string>

struct AVFormatContext;
struct AVPacket;
struct AVStream;

std::string recordingsDirectory();
bool ensureRecordingsDirectory(const std::string &directory);
void recoverInterruptedClips();

class ClipRecorder {
public:
    enum class State { Idle, Starting, Recording, Saving, Saved, Interrupted, Empty, Unavailable, Failed };
    using Clock = std::chrono::steady_clock;

    struct Status {
        State state = State::Idle;
        Clock::time_point changedAt{};
        Clock::time_point startedAt{};
        int seconds = 0;
        std::time_t fileTime = 0;
    };

    explicit ClipRecorder(const std::string &cameraName, const char *variant = "");
    Status status() const;
    void toggle(bool canStart, std::time_t fileTime = std::time(nullptr));

    // Called only by the camera worker.
    void beginConnection();
    void process(Clock::time_point packetReceivedAt, AVFormatContext &input,
                 AVStream &stream, const AVPacket &packet);
    void endConnection(bool connectionLost);

private:
    bool open(AVFormatContext &input, AVStream &stream, std::time_t fileTime);
    void finish(bool connectionLost);
    bool write(Clock::time_point receivedAt, const AVStream &stream, const AVPacket &packet);
    bool checkpoint();
    bool close(bool save);
    void complete(State state);

    const std::string name_;
    mutable std::mutex mutex_;
    Status status_;
    bool connected_ = false;

    AVFormatContext *output_ = nullptr;
    std::string partialPath_;
    std::string finalPath_;
    int partialDescriptor_ = -1;
    Clock::time_point lastCheckpoint_{};
    bool recoverable_ = false;
    bool mp4_ = false;
    int64_t origin_;
    int64_t lastDts_;
    int64_t lastDuration_ = 0;
    int64_t checkpointEndDts_ = 0;
    Clock::time_point firstPacketAt_{};
    int64_t frameTicks_ = 1;
    int64_t clipEndUs_ = 0;
    bool hasVideo_ = false;
};

#endif
