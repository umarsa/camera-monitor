#ifndef CAMERA_MONITOR_SETTINGS_BRIDGE_H
#define CAMERA_MONITOR_SETTINGS_BRIDGE_H

#define CAMERA_MONITOR_MAX_CAMERAS 4
#define CAMERA_MONITOR_NAME_CAPACITY 64
#define CAMERA_MONITOR_URL_CAPACITY 2048

enum CameraMonitorLayout {
    CAMERA_MONITOR_LAYOUT_VERTICAL = 0,
    CAMERA_MONITOR_LAYOUT_GRID = 1,
    CAMERA_MONITOR_LAYOUT_HORIZONTAL = 2,
};

struct CameraMonitorCameraSetting {
    char name[CAMERA_MONITOR_NAME_CAPACITY];
    char mainUrl[CAMERA_MONITOR_URL_CAPACITY];
    char secondaryUrl[CAMERA_MONITOR_URL_CAPACITY];
    int delaySeconds;
};

struct CameraMonitorSettings {
    int cameraCount;
    int layout;
    CameraMonitorCameraSetting cameras[CAMERA_MONITOR_MAX_CAMERAS];
};

enum CameraMonitorRecordingButtonState {
    CAMERA_MONITOR_RECORD_BUTTON_READY,
    CAMERA_MONITOR_RECORD_BUTTON_ACTIVE,
    CAMERA_MONITOR_RECORD_BUTTON_SAVING,
};

struct CameraMonitorRecordingButton {
    int x;
    int y;
    int width;
    int height;
    CameraMonitorRecordingButtonState state;
    const char *cameraName;
};

// Device ID for pointer events forwarded from the native monitor window.
constexpr unsigned int kCameraMonitorFeedMouse = 0x43414dU;

struct SDL_Window;

extern "C" {
void configureMacWindowAspect(SDL_Window *window, double width, double height);
void configureMacApplicationMenu(void);
void installMacInputMonitor(SDL_Window *window);
void updateMacRecordingButtons(SDL_Window *window, int width, int height,
                               const CameraMonitorRecordingButton *buttons, int count);
unsigned int consumeMacRecordingRequests(void);
int consumeMacSettingsRequest(void);
int showMacSettingsDialog(SDL_Window *parent, CameraMonitorSettings *settings);
}

#endif
