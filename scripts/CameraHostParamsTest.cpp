#include "CameraHostParams.h"
#include <cassert>
#include <cstdio>

int main() {
    const std::string parameters =
        "preview-size=640x480;picture-size=4096x3072;"
        "picture-size-values=4096x3072,4096x2304,1920x1440,1600x1200,1920x1080,1280x960;"
        "focus-mode-values=infinity,auto,macro,continuous-video,continuous-picture;"
        "preview-fps-range=15000,30000";
    assert(camerahost::parameterValue(parameters, "preview-size") == "640x480");
    assert(camerahost::parameterValue(parameters, "picture-size-values") ==
           "4096x3072,4096x2304,1920x1440,1600x1200,1920x1080,1280x960");
    assert(camerahost::parameterValue(parameters, "missing").empty());
    assert(camerahost::parameterValue(parameters, "focus-mode-values") ==
           "infinity,auto,macro,continuous-video,continuous-picture");

    assert(camerahost::setParameter(parameters, "picture-size", "1920x1440") ==
           "preview-size=640x480;picture-size-values=4096x3072,4096x2304,1920x1440,1600x1200,1920x1080,1280x960;"
           "focus-mode-values=infinity,auto,macro,continuous-video,continuous-picture;"
           "preview-fps-range=15000,30000;picture-size=1920x1440");
    assert(camerahost::setParameter("a=1;b=2", "a", "3") == "b=2;a=3");

    int32_t width = 0, height = 0;
    assert(camerahost::choosePictureSize("4096x3072,1920x1440,1600x1200,1920x1080",
                                         1920, 1440, &width, &height));
    assert(width == 1920 && height == 1440);
    assert(camerahost::choosePictureSize("2880x2160,1920x1440,1280x720",
                                         1920, 1440, &width, &height));
    assert(width == 1920 && height == 1440);
    assert(camerahost::choosePictureSize("2880x2160,1920x1080,1280x720",
                                         1920, 1440, &width, &height));
    assert(width == 1920 && height == 1080);
    assert(!camerahost::choosePictureSize("4096x3072,2880x2160", 1920, 1440, &width, &height));

    assert(camerahost::chooseFocusMode("infinity,auto,macro,continuous-video,continuous-picture") ==
           "continuous-picture");
    assert(camerahost::chooseFocusMode("fixed").empty());
    assert(camerahost::chooseFocusMode("fixed,auto") == "auto");
    assert(camerahost::chooseFocusMode("fixed,continuous-video") == "continuous-video");
    printf("camera host params ok\n");
    return 0;
}
