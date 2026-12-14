#pragma once
#include <QtWidgets>
#include <array>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <unistd.h>

struct Grade {
    enum Index { Exposure, Contrast, Shadows, Highlights, Saturation, Warmth, Tint, Sharpness, Count };
    std::array<int, Count> value{};
    bool bypass = false;
    int get(Index i) const { return bypass ? 0 : value[i]; }
};

class ImagePanel final : public QScrollArea {
    struct Adjustment {
        QString key;
        QSlider *slider;
        QLabel *number;
    };
    Grade &grade;
    QWidget *preview;
    QVBoxLayout *rows;
    Adjustment brightness;
    std::array<Adjustment, Grade::Count> adjustments;
    QPushButton *neutral, *bypass;
    QLabel *notice;
    QString device;
    int cameraDefault = 0;
    QTimer commit;

    QLabel *label(QString text, bool section = false) {
        auto l = new QLabel(text);
        l->setWordWrap(true);
        l->setStyleSheet(section ? "color:#95e3cb;font-weight:600;font-size:13px;"
                                 : "color:#aebbc3;font-size:12px;");
        rows->addWidget(l);
        return l;
    }
    Adjustment row(QString key, QString name, int lo, int hi, QString tip) {
        auto h = new QHBoxLayout;
        auto title = new QLabel(name);
        auto value = new QLabel;
        value->setStyleSheet("color:#b8eedc;");
        h->addWidget(title);
        h->addStretch();
        h->addWidget(value);
        rows->addLayout(h);
        auto s = new QSlider(Qt::Horizontal);
        s->setRange(lo, hi);
        s->setSingleStep(1);
        s->setPageStep(10);
        s->setFixedHeight(18);
        s->setAccessibleName(name);
        title->setBuddy(s);
        title->setToolTip(tip);
        s->setToolTip(tip);
        rows->addWidget(s);
        auto showValue = [value, key](int n) {
            QString sign = n > 0 ? "+" : "";
            value->setText(
                sign + (key == "exposure" ? QString::number(n / 10., 'f', 1) + " EV" : QString::number(n)));
        };
        connect(s, &QSlider::valueChanged, this, showValue);
        showValue(0);
        return {key, s, value};
    }

    // Open only for control requests. Do not keep an extra camera handle while idle.
    bool accessBrightness(bool write) {
        if (device.isEmpty())
            return false;
        const int fd = ::open(QFile::encodeName(device).constData(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            return false;
        v4l2_queryctrl info{};
        info.id = V4L2_CID_BRIGHTNESS;
        v4l2_control ctrl{};
        ctrl.id = V4L2_CID_BRIGHTNESS;
        bool ok = ::ioctl(fd, VIDIOC_QUERYCTRL, &info) == 0 &&
                  !(info.flags & (V4L2_CTRL_FLAG_DISABLED | V4L2_CTRL_FLAG_READ_ONLY));
        if (write && ok) {
            ctrl.value = brightness.slider->value();
            ok = ::ioctl(fd, VIDIOC_S_CTRL, &ctrl) == 0;
        }
        if (ok)
            ok = ::ioctl(fd, VIDIOC_G_CTRL, &ctrl) == 0;
        ::close(fd);
        if (!ok)
            return false;
        cameraDefault = info.default_value;
        QSignalBlocker block(brightness.slider);
        brightness.slider->setRange(info.minimum, info.maximum);
        brightness.slider->setSingleStep(qMax(1, info.step));
        brightness.slider->setValue(ctrl.value);
        brightness.number->setText(QString::number(ctrl.value));
        return true;
    }
    void updateDevice(bool write) {
        bool ok = accessBrightness(write);
        brightness.slider->setEnabled(ok);
        neutral->setEnabled(ok);
        if (!ok)
            brightness.number->setText("—");
        notice->setText(
            !ok && !device.isEmpty()
                ? "Camera brightness unavailable. Reconnect to retry."
                : "Fixed f/1.9 aperture. ISO and shutter speed are unavailable in webcam mode.");
    }

  public:
    explicit ImagePanel(Grade &grade, QWidget *preview, QSettings &settings, bool testing)
        : grade(grade), preview(preview) {
        setFrameShape(QFrame::NoFrame);
        setFixedWidth(302);
        setWidgetResizable(true);
        setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        auto body = new QWidget;
        rows = new QVBoxLayout(body);
        rows->setContentsMargins(18, 12, 18, 12);
        rows->setSpacing(4);
        setWidget(body);
        auto cameraHead = new QHBoxLayout;
        auto cameraHeading = new QLabel("Camera");
        cameraHeading->setObjectName("heading");
        cameraHead->addWidget(cameraHeading);
        cameraHead->addStretch();
        neutral = new QPushButton("Default");
        neutral->setToolTip("Restore the X4’s factory brightness value");
        cameraHead->addWidget(neutral);
        rows->addLayout(cameraHead);
        brightness = row("brightness", "Brightness", -256, 256,
                         "Changes the X4 itself, including the direct USB feed.");
        notice = label("");
        commit.setSingleShot(true);
        connect(&commit, &QTimer::timeout, this, [this]() { updateDevice(true); });
        connect(brightness.slider, &QSlider::valueChanged, this, [this]() {
            if (!commit.isActive())
                commit.start(40);
        });
        connect(neutral, &QPushButton::clicked, this,
                [this]() { brightness.slider->setValue(cameraDefault); });
        setCamera({});
        rows->addSpacing(8);
        auto divider = new QFrame;
        divider->setFixedHeight(1);
        divider->setStyleSheet("background:#35414a;");
        rows->addWidget(divider);
        rows->addSpacing(6);
        auto tools = new QHBoxLayout;
        auto software = new QLabel("Software");
        software->setObjectName("heading");
        tools->addWidget(software);
        tools->addStretch();
        bypass = new QPushButton("Bypass");
        bypass->setCheckable(true);
        bypass->setToolTip("Toggle all software effects without losing your settings");
        auto reset = new QPushButton("Reset");
        reset->setToolTip("Reset software only. Keep the camera brightness and framing.");
        tools->addWidget(bypass);
        tools->addWidget(reset);
        rows->addLayout(tools);
        label("Applies to preview and shared video.");
        rows->addSpacing(4);
        auto add = [&](Grade::Index i, QString key, QString name, int min, int max, QString tip) {
            auto &a = adjustments[i];
            a = row(key, name, min, max, tip);
            connect(a.slider, &QSlider::valueChanged, this, [this, i](int n) {
                this->grade.value[i] = n;
                this->preview->update();
            });
            if (!testing)
                a.slider->setValue(settings.value("image/" + key, 0).toInt());
        };
        add(Grade::Exposure, "exposure", "Digital exposure", -30, 30,
            "Brighten or darken the video in tenths of a stop. Sensor ISO is unchanged.");
        add(Grade::Contrast, "contrast", "Contrast", -100, 100,
            "Increase or soften the difference between light and dark.");
        add(Grade::Shadows, "shadows", "Shadows", -100, 100, "Lighten or deepen dark tones.");
        add(Grade::Highlights, "highlights", "Highlights", -100, 100,
            "Adjust bright tones. Clipped details cannot be recovered.");
        add(Grade::Saturation, "saturation", "Saturation", -100, 100,
            "Adjust color intensity. Set to −100 for black and white.");
        add(Grade::Warmth, "warmth", "Warmth", -100, 100,
            "Move left for cooler tones or right for warmer tones.");
        add(Grade::Tint, "tint", "Tint", -100, 100, "Move left for green or right for magenta.");
        add(Grade::Sharpness, "sharpness", "Sharpness", 0, 100, "Emphasize fine image detail.");
        rows->addStretch(1);
        connect(bypass, &QPushButton::toggled, this, [this](bool checked) {
            this->grade.bypass = checked;
            for (auto &a : adjustments)
                a.slider->setEnabled(!checked);
            this->preview->update();
        });
        connect(reset, &QPushButton::clicked, this, [this]() { resetSoftware(); });
        if (!testing)
            bypass->setChecked(settings.value("image/bypass", false).toBool());
    }
    void resetSoftware() {
        bypass->setChecked(false);
        for (auto &a : adjustments)
            a.slider->setValue(0);
    }
    void save(QSettings &settings) const {
        settings.setValue("image/bypass", grade.bypass);
        for (auto &a : adjustments)
            settings.setValue("image/" + a.key, a.slider->value());
    }
    void setCamera(QString path) {
        if (commit.isActive()) {
            commit.stop();
            accessBrightness(true);
        }
        device = path;
        updateDevice(false);
    }
    void setAdjustment(Grade::Index i, int value) { adjustments[i].slider->setValue(value); }
    void toggleBypass() { bypass->click(); }
};
