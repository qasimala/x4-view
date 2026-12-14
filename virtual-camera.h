#pragma once
#include "pipewire-camera.h"
#include <QByteArray>
#include <QString>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <unistd.h>
extern "C" {
#include <libswscale/swscale.h>
}

// Publish only to the named v4l2loopback output. Never write to a physical camera.
class VirtualCamera {
  public:
    static constexpr int width = 1280, height = 720;
    VirtualCamera() = default;
    VirtualCamera(const VirtualCamera &) = delete;
    VirtualCamera &operator=(const VirtualCamera &) = delete;
    ~VirtualCamera() { stop(); }
    bool running() const { return fd >= 0 || pipewire.running(); }
    bool hasPipeWire() const { return pipewire.running(); }
    bool hasV4l() const { return fd >= 0; }
    PipeWireCamera pipewire;
    int sent = 0;
    QString error;
    bool start() {
        if (running())
            return true;
        error.clear();
        bool device = openDevice();
        if (!pipewire.start(width, height) && !device)
            return fail("Virtual camera unavailable. Check PipeWire and /dev/video42.");
        converter = sws_getContext(width, height, AV_PIX_FMT_RGBA, width, height, AV_PIX_FMT_YUYV422,
                                   SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
        if (!converter)
            return fail("Could not initialize the webcam color conversion.");
        out.resize(width * height * 2);
        return true;
    }
    bool send(const uchar *rgba) {
        if (!running())
            return false;
        const uint8_t *src[] = {rgba, nullptr, nullptr, nullptr};
        int stride[] = {width * 4, 0, 0, 0};
        uint8_t *dst[] = {reinterpret_cast<uchar *>(out.data()), nullptr, nullptr, nullptr};
        int dstStride[] = {width * 2, 0, 0, 0};
        if (sws_scale(converter, src, stride, 0, height, dst, dstStride) != height)
            return fail("Webcam frame conversion failed.");
        pipewire.send(out);
        if (fd < 0) {
            if (!pipewire.running())
                return fail("PipeWire camera disconnected.");
            ++sent;
            return true;
        }
        auto n = ::write(fd, out.constData(), out.size());
        if (n < 0 && (errno == EAGAIN || errno == EINTR))
            return true;
        if (n != out.size())
            return fail("Could not send a frame to X4 View. Close other camera producers and retry.");
        ++sent;
        return true;
    }
    void stop() {
        pipewire.stop();
        // Clear the last image for clients that keep the device open.
        if (fd >= 0 && converter && !out.isEmpty()) {
            for (int i = 0; i < out.size(); i += 2) {
                out[i] = 16;
                out[i + 1] = char(128);
            }
            auto n = ::write(fd, out.constData(), out.size());
            Q_UNUSED(n);
        }
        if (fd >= 0)
            ::close(fd);
        fd = -1;
        sws_freeContext(converter);
        converter = nullptr;
    }

  private:
    bool openDevice() {
        fd = ::open("/dev/video42", O_RDWR | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
        if (fd < 0)
            return unavailable(QString::fromLocal8Bit(strerror(errno)));
        v4l2_capability caps{};
        if (ioctl(fd, VIDIOC_QUERYCAP, &caps) < 0 || QByteArray((char *)caps.driver) != "v4l2 loopback" ||
            QByteArray((char *)caps.card) != "X4 View" || !(caps.device_caps & V4L2_CAP_VIDEO_OUTPUT))
            return unavailable("The X4 View virtual output is busy or unavailable.");
        v4l2_format format{};
        format.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
        auto &pix = format.fmt.pix;
        pix.width = width;
        pix.height = height;
        pix.pixelformat = V4L2_PIX_FMT_YUYV;
        pix.field = V4L2_FIELD_NONE;
        pix.bytesperline = width * 2;
        pix.sizeimage = width * height * 2;
        pix.colorspace = V4L2_COLORSPACE_SMPTE170M;
        if (ioctl(fd, VIDIOC_S_FMT, &format) < 0 || pix.width != width || pix.height != height ||
            pix.pixelformat != V4L2_PIX_FMT_YUYV || pix.sizeimage != width * height * 2)
            return unavailable(
                "Cannot configure the virtual webcam at 1280 × 720. Close other camera producers "
                "and retry.");
        v4l2_streamparm param{};
        param.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
        param.parm.output.timeperframe = {1, 30};
        ioctl(fd, VIDIOC_S_PARM, &param);
        return true;
    }
    bool unavailable(const QString &why) {
        qWarning() << "Virtual camera V4L2:" << why;
        if (fd >= 0)
            ::close(fd);
        fd = -1;
        return false;
    }
    bool fail(const QString &why) {
        error = why;
        stop();
        return false;
    }
    int fd = -1;
    SwsContext *converter = nullptr;
    QByteArray out;
};
