#include "camera-input.h"
#include "image-controls.h"
#include "virtual-camera.h"
#include <QOpenGLExtraFunctions>
#include <QOpenGLFramebufferObject>
#include <QOpenGLShaderProgram>
#include <QOpenGLWidget>
#include <QtWidgets>
#include <cmath>
#include <functional>

struct Framing {
    double yaw, pitch, roll, fov;
};

// Coordinates are fractions of the source half-width and half-height, with +Y up.
// Fit a rotated 16:9 rectangle inside the feed before applying the user's zoom.
struct LensCrop {
    static constexpr double aspect = 16. / 9.;
    double scale, travelX, travelY;
    LensCrop(double roll, double field) {
        double angle = qDegreesToRadians(roll);
        double c = std::abs(std::cos(angle)), s = std::abs(std::sin(angle));
        double w = c + s / aspect, h = c + s * aspect;
        scale = (field / 100.) / std::max(w, h);
        travelX = std::max(0., 1. - w * scale);
        travelY = std::max(0., 1. - h * scale);
    }
};

class View : public QOpenGLWidget, protected QOpenGLExtraFunctions {
    QOpenGLShaderProgram program;
    GLuint vao = 0, texture = 0;
    QImage pending;
    QSize allocated;
    std::unique_ptr<QOpenGLFramebufferObject> output;
    QByteArray pixels;
    bool rolling = false;
    bool haveTexture = false, initialized = false;
    QPointF last;

  public:
    double yaw = 0, pitch = 0, roll = 0, fov = 85;
    Grade grade;
    bool direct = false;
    QSize inputSize() const { return direct ? QSize(1920, 1080) : QSize(2880, 1440); }
    int presented = 0;
    VirtualCamera camera;
    bool publish = false;
    std::function<void(bool)> outputStatus;
    std::function<void()> changed, full;
    std::function<void(QString)> error;
    explicit View(QWidget *parent) : QOpenGLWidget(parent) {
        setCursor(Qt::OpenHandCursor);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    }
    ~View() override {
        if (initialized && isValid()) {
            makeCurrent();
            output.reset();
            glDeleteTextures(1, &texture);
            glDeleteVertexArrays(1, &vao);
            doneCurrent();
        }
    }
    void frame(const QImage &img) {
        pending = img;
        // A minimized Wayland surface may receive no paint events. Drive the
        // virtual camera from input frames, independently of window repaint.
        if (publish && initialized && isValid()) {
            makeCurrent();
            upload();
            const bool wasRunning = camera.running(), hadPipeWire = camera.hasPipeWire();
            if (!output)
                output =
                    std::make_unique<QOpenGLFramebufferObject>(VirtualCamera::width, VirtualCamera::height);
            if (!output->isValid() || !output->bind()) {
                camera.stop();
                camera.error = "The webcam render target is unavailable.";
            } else {
                glViewport(0, 0, VirtualCamera::width, VirtualCamera::height);
                draw(true);
                pixels.resize(VirtualCamera::width * VirtualCamera::height * 4);
                glReadPixels(0, 0, VirtualCamera::width, VirtualCamera::height, GL_RGBA, GL_UNSIGNED_BYTE,
                             pixels.data());
                glBindFramebuffer(GL_FRAMEBUFFER, defaultFramebufferObject());
                if (camera.start())
                    camera.send(reinterpret_cast<const uchar *>(pixels.constData()));
            }
            doneCurrent();
            if (!camera.running())
                publish = false;
            if (outputStatus && (!camera.running() || !wasRunning || hadPipeWire != camera.hasPipeWire()))
                outputStatus(camera.running());
        }
        update();
    }
    void clear() {
        camera.stop();
        pending = {};
        haveTexture = false;
        update();
    }
    void adjust(double y, double p, double r, double f) {
        yaw = direct ? std::clamp(y, -100., 100.) : std::remainder(y, 360.);
        pitch = direct ? std::clamp(p, -100., 100.) : std::clamp(p, -89.9, 89.9);
        roll = std::remainder(r, 360.);
        fov = direct ? std::clamp(f, 25., 100.) : std::clamp(f, 35., 115.);
        if (changed)
            changed();
        update();
    }
    // Leave room for movement when a pan starts at the widest setting.
    double panField(double dx, double dy) const {
        if (direct && fov == 100) {
            LensCrop crop(roll, fov);
            if ((std::abs(dx) > 1e-6 && crop.travelX < 1e-6) ||
                (std::abs(dy) > 1e-6 && crop.travelY < 1e-6))
                return 90;
        }
        return fov;
    }
    void initializeGL() override {
        initializeOpenGLFunctions();
        if (!program.addShaderFromSourceCode(QOpenGLShader::Vertex, R"(
#version 300 es
precision highp float;
out vec2 pos;
void main(){
    vec2 v=vec2((gl_VertexID<<1)&2,gl_VertexID&2);
    pos=v*2.0-1.0;
    gl_Position=vec4(pos,0,1);
})") || !program.addShaderFromSourceCode(QOpenGLShader::Fragment, R"(
#version 300 es
precision highp float;
uniform sampler2D panorama;
uniform vec3 angles;
uniform float extent;
uniform float yDirection;
uniform bool directFeed;
uniform vec2 lensCenter;
uniform vec4 tone;
uniform vec4 chroma;
in vec2 pos;
out vec4 color;
const float pi=3.14159265359;
const vec3 luma=vec3(.2126,.7152,.0722);
vec4 corrected(vec2 uv){
    vec3 rgb=texture(panorama,uv).rgb;
    if(chroma.w>0.){
        vec2 pixel=1./vec2(textureSize(panorama,0));
        vec3 blur=.25*(texture(panorama,uv+vec2(pixel.x,0.)).rgb+
                       texture(panorama,uv-vec2(pixel.x,0.)).rgb+
                       texture(panorama,uv+vec2(0.,pixel.y)).rgb+
                       texture(panorama,uv-vec2(0.,pixel.y)).rgb);
        rgb+=(rgb-blur)*(1.5*chroma.w);
    }
    // Approximate a linear-light exposure change on the gamma-encoded webcam image.
    rgb*=exp2(vec3(tone.x/2.2)+vec3(.22*chroma.y+.09*chroma.z,-.14*chroma.z,-.22*chroma.y+.09*chroma.z));
    float y=clamp(dot(rgb,luma),0.,1.);
    rgb+=1.28*y*(1.-y)*mix(tone.z,tone.w,smoothstep(.15,.85,y));
    rgb=(rgb-.5)*exp2(tone.y)+.5;
    rgb=mix(vec3(dot(rgb,luma)),rgb,1.+chroma.x);
    return vec4(clamp(rgb,0.,1.),1.);
}
void main(){
    vec3 c=cos(angles), s=sin(angles);
    vec2 v=pos*vec2(1.,yDirection*9./16.)*extent;
    vec2 xy=mat2(c.z,s.z,-s.z,c.z)*v;
    if (directFeed) {
        vec2 source=lensCenter+xy*vec2(1.,16./9.);
        color=corrected(.5+vec2(.5,-.5)*source);
        return;
    }
    vec3 ray=normalize(vec3(xy.x,xy.y*c.y+s.y,c.y-xy.y*s.y));
    float u=0.5+(atan(ray.x,ray.z)+angles.x)/(2.*pi);
    float t=0.5-asin(clamp(ray.y,-1.,1.))/pi;
    color=corrected(vec2(u,t));
})") || !program.link()) {
            qWarning() << program.log();
            error("Could not start the perspective renderer.");
            return;
        }
        glGenVertexArrays(1, &vao);
        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        allocated = {};
        initialized = true;
    }
    void upload() {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texture);
        if (!pending.isNull()) {
            auto img = pending.convertToFormat(QImage::Format_RGBA8888);
            if (allocated != img.size()) {
                allocated = img.size();
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, direct ? GL_CLAMP_TO_EDGE : GL_REPEAT);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, img.width(), img.height(), 0, GL_RGBA,
                             GL_UNSIGNED_BYTE, img.constBits());
            } else
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, img.width(), img.height(), GL_RGBA,
                                GL_UNSIGNED_BYTE, img.constBits());
            pending = {};
            haveTexture = true;
            ++presented;
        }
    }
    void paintGL() override {
        if (!initialized)
            return;
        glClearColor(0.015, 0.02, 0.03, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        upload();
        if (!haveTexture)
            return;
        int w = qRound(width() * devicePixelRatioF()), h = qRound(height() * devicePixelRatioF());
        int vw = qMin(w, qRound(h * 16. / 9)), vh = qMin(h, qRound(w * 9. / 16));
        glViewport((w - vw) / 2, (h - vh) / 2, vw, vh);
        draw(false);
    }
    void draw(bool readback) {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texture);
        program.bind();
        program.setUniformValue("panorama", 0);
        program.setUniformValue("directFeed", int(direct));
        program.setUniformValue(
            "tone", QVector4D(grade.get(Grade::Exposure) / 10.f, grade.get(Grade::Contrast) / 100.f,
                              grade.get(Grade::Shadows) / 100.f, grade.get(Grade::Highlights) / 100.f));
        program.setUniformValue(
            "chroma", QVector4D(grade.get(Grade::Saturation) / 100.f, grade.get(Grade::Warmth) / 100.f,
                                grade.get(Grade::Tint) / 100.f, grade.get(Grade::Sharpness) / 100.f));
        program.setUniformValue("yDirection", readback ? -1.f : 1.f);
        program.setUniformValue(
            "angles", QVector3D(qDegreesToRadians(yaw), qDegreesToRadians(pitch), qDegreesToRadians(roll)));
        if (direct) {
            LensCrop crop(roll, fov);
            program.setUniformValue("extent", float(crop.scale));
            program.setUniformValue("lensCenter",
                                    QVector2D(yaw * crop.travelX / 100., pitch * crop.travelY / 100.));
        } else
            program.setUniformValue("extent", float(std::tan(qDegreesToRadians(fov) / 2)));
        glBindVertexArray(vao);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        program.release();
    }
    void mousePressEvent(QMouseEvent *e) override {
        last = e->position();
        rolling = e->button() == Qt::RightButton || e->modifiers().testFlag(Qt::ShiftModifier);
        setCursor(rolling ? Qt::SizeHorCursor : Qt::ClosedHandCursor);
    }
    void mouseReleaseEvent(QMouseEvent *) override { setCursor(Qt::OpenHandCursor); }
    void mouseMoveEvent(QMouseEvent *e) override {
        if (!(e->buttons() & (Qt::RightButton | Qt::LeftButton)))
            return;
        QPointF d = e->position() - last;
        last = e->position();
        if (rolling) {
            adjust(yaw, pitch, roll + d.x() * 0.25, fov);
            return;
        }
        double viewportWidth = qMax(1., qMin(double(width()), height() * 16. / 9));
        double a = qDegreesToRadians(roll);
        double dx = d.x() * std::cos(a) + d.y() * std::sin(a),
               dy = d.y() * std::cos(a) - d.x() * std::sin(a);
        if (direct) {
            double field = panField(dx, dy);
            LensCrop crop(roll, field);
            double factor = 200. * crop.scale / viewportWidth;
            adjust(yaw - dx * factor / std::max(1e-6, crop.travelX),
                   pitch + dy * factor * LensCrop::aspect / std::max(1e-6, crop.travelY), roll, field);
            return;
        }
        double k = 2 * std::tan(qDegreesToRadians(fov) / 2) / viewportWidth;
        adjust(yaw - qRadiansToDegrees(std::atan(k * dx)) / qMax(.26, std::cos(qDegreesToRadians(pitch))),
               pitch + qRadiansToDegrees(std::atan(k * dy)), roll, fov);
    }
    void mouseDoubleClickEvent(QMouseEvent *) override { full(); }
    void wheelEvent(QWheelEvent *e) override {
        double delta = e->angleDelta().y() / 120.;
        if (!e->pixelDelta().isNull())
            delta = e->pixelDelta().y() / 40.;
        if (e->modifiers().testFlag(Qt::ShiftModifier))
            adjust(yaw, pitch, roll + delta, fov);
        else
            adjust(yaw, pitch, roll, fov - 3 * delta);
        e->accept();
    }
};

int main(int argc, char **argv) {
    QSurfaceFormat fmt;
    fmt.setRenderableType(QSurfaceFormat::OpenGLES);
    fmt.setVersion(3, 0);
    QSurfaceFormat::setDefaultFormat(fmt);
    QApplication app(argc, argv);
    app.setDesktopFileName("x4-view");
    app.setApplicationName("X4 View");
    app.setOrganizationName("LocalCamera");
    const bool test = app.arguments().contains("--test"), check = app.arguments().contains("--check");
    QWidget window;
    window.setWindowTitle("X4 View");
    window.setWindowIcon(QIcon::fromTheme("camera-video"));
    window.setMinimumSize(880, 410);
    window.setStyleSheet(R"(
        QWidget { background:#14191e; color:#ecf0f3; font-size:14px; }
        QLabel#heading {font-weight:700;font-size:17px;}
        QLabel#muted {color:#acb8c1;font-size:13px;}
        QPushButton,QSpinBox {background:#242c33; border:1px solid #39434b; border-radius:6px; padding:6px 10px;}
        QPushButton:hover,QSpinBox:hover {background:#35414a;}
        QPushButton:checked {background:#1d4139; color:#a1e5d1;border-color:#528b7e;}
        QPushButton:pressed {background:#455966;}
        QPushButton#primary {background:#b8eedc;color:#102c26;font-weight:600; border:1px solid #b8eedc;}
        QSlider::groove:horizontal {background:#45535d;height:4px;border-radius:2px;}
        QSlider::handle:horizontal {width:14px;margin:-5px 0;background:#a1e5d1;border-radius:7px;}
        QSlider::sub-page:horizontal {background:#73ccb5;border-radius:2px;}
        QPushButton:disabled,QSpinBox:disabled {color:#86929c;}
        QSlider::handle:horizontal:disabled,QSlider::sub-page:horizontal:disabled {background:#53616b;}
    )");
    auto layout = new QVBoxLayout(&window);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    auto bar = [&]() {
        auto box = new QWidget;
        auto row = new QHBoxLayout(box);
        row->setContentsMargins(14, 10, 14, 10);
        row->setSpacing(10);
        layout->addWidget(box);
        return row;
    };
    auto top = bar();
    auto name = new QLabel("X4 View");
    name->setObjectName("heading");
    top->addWidget(name);
    auto source = new QComboBox;
    source->addItems({"360° view", "Lens · 1080p"});
    source->setToolTip("360° view reframes the panorama. Lens requests the X4’s 1920 × 1080 feed. Use the "
                       "camera to choose the view.");
    source->setStyleSheet(
        "QComboBox { padding:6px 12px; border:1px solid #45535d; border-radius:6px; background:#242c33; } "
        "QComboBox QAbstractItemView {selection-background-color:#26564b;}");
    top->addWidget(source);
    auto state = new QLabel("Connecting…");
    top->addWidget(state);

    const QString guide = "Drag to aim   ·   Right-drag to roll   ·   Scroll to zoom";
    auto help = new QLabel(guide);
    help->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    help->setMinimumWidth(0);
    help->setObjectName("muted");
    top->addWidget(help, 1);
    help->setAlignment(Qt::AlignCenter);
    top->addSpacing(8);
    auto modes = new QButtonGroup(&window);
    enum Mode { Off, Preview, Share };
    auto button = [&](Mode mode, QString text, QString tip) {
        auto b = new QPushButton(text);
        b->setCheckable(true);
        b->setToolTip(tip);
        modes->addButton(b, mode);
        top->addWidget(b);
        return b;
    };
    auto off =
        button(Off, "Camera off",
               "Stop the preview and both virtual outputs. Release the X4 for direct use in other apps.");
    auto preview = button(Preview, "Preview only",
                          "Use the X4 locally through PipeWire without sending a virtual camera.");
    auto share = button(
        Share, "Share to apps",
        "In OBS select Video Capture Device (V4L2) → X4 View. Only the flat 720p picture is shared.");
    auto imageButton = new QPushButton("Image   I");
    imageButton->setCheckable(true);
    imageButton->setToolTip("Show or hide camera brightness and image adjustments (I)");
    top->addWidget(imageButton);
    auto clean = new QPushButton("Clean view   C");
    clean->setToolTip("Hide controls for capture. Press C or Esc to return.");
    top->addWidget(clean);
    View *view = new View(&window);
    auto middle = new QHBoxLayout;
    middle->setSpacing(0);
    layout->addLayout(middle, 1);
    middle->addWidget(view, 1);
    auto msg = new QLabel("Opening Insta360 X4…", view);
    msg->setTextFormat(Qt::PlainText);
    msg->setAlignment(Qt::AlignCenter);
    msg->setWordWrap(true);
    msg->setStyleSheet("background:transparent;color:#c4cfd9;font-size:16px;");
    auto messageLayout = new QVBoxLayout(view);
    messageLayout->addWidget(msg);
    auto bottom = bar();
    auto spin = [&](QString label, int bound) {
        if (!label.isEmpty())
            bottom->addWidget(new QLabel(label));
        auto s = new QSpinBox;
        s->setRange(-bound, bound);
        s->setSuffix("°");
        s->setButtonSymbols(QAbstractSpinBox::NoButtons);
        s->setFixedWidth(78);
        s->setAlignment(Qt::AlignCenter);
        s->setKeyboardTracking(false);
        bottom->addWidget(s);
        return s;
    };
    auto pan = spin("Pan", 180), tilt = spin("Tilt", 90);
    bottom->addSpacing(4);
    bottom->addWidget(new QLabel("Roll"));
    auto bank = new QSlider(Qt::Horizontal);
    bank->setRange(-180, 180);
    bank->setMinimumWidth(82);
    bank->setToolTip("Right-drag on the picture to roll. Shift + wheel for fine adjustments.");
    bottom->addWidget(bank, 1);
    auto roll = spin("", 180);
    auto level = new QPushButton("Level");
    level->setToolTip("Reset only roll to 0° (L)");
    bottom->addWidget(level);
    bottom->addSpacing(6);
    bottom->addWidget(new QLabel("Field of view"));
    auto fov = new QSlider(Qt::Horizontal);
    fov->setRange(35, 115);
    bottom->addWidget(fov, 1);
    auto angle = new QLabel;
    angle->setMinimumWidth(38);
    bottom->addWidget(angle);
    auto reset = new QPushButton("Reset");
    bottom->addWidget(reset);
    auto apply = [&]() {
        QSignalBlocker a(pan), b(tilt), c(roll), d(fov), e(bank);
        bank->setValue(qRound(view->roll));
        pan->setValue(qRound(view->yaw));
        tilt->setValue(qRound(view->pitch));
        roll->setValue(qRound(view->roll));
        fov->setValue(qRound(view->fov));
        angle->setText(QString::number(fov->value()) + (view->direct ? "%" : "°"));
    };
    view->changed = apply;
    QSettings prefs;
    const bool lensTest = app.arguments().contains("--lens-test");
    auto panel = new ImagePanel(view->grade, view, prefs, test || check || lensTest);
    middle->addWidget(panel);
    imageButton->setChecked(test || prefs.value("image/visible", true).toBool());
    panel->setVisible(imageButton->isChecked());
    auto panelWidth = [&]() { return imageButton->isChecked() ? panel->width() : 0; };
    QObject::connect(imageButton, &QPushButton::toggled, [&](bool on) {
        panel->setVisible(on);
        if (!window.isMaximized() && !window.isFullScreen()) {
            int target = window.width() + (on ? 1 : -1) * panel->width();
            window.resize(qMin(target, window.screen()->availableGeometry().width()), window.height());
        }
    });
    auto levelView = [&]() { view->adjust(view->yaw, view->pitch, 0, view->fov); };
    QObject::connect(level, &QPushButton::clicked, levelView);
    QObject::connect(bank, &QSlider::valueChanged,
                     [&](int x) { view->adjust(view->yaw, view->pitch, x, view->fov); });
    view->outputStatus = [&](bool success) {
        if (success) {
            state->setText(view->camera.hasV4l() && view->camera.hasPipeWire() ? "●  Sharing"
                           : view->camera.hasV4l()                             ? "●  V4L2 only"
                                                                               : "●  PipeWire only");
        } else {
            qWarning() << "Virtual camera:" << view->camera.error;
            preview->setChecked(true);
            state->setText("●  Preview");
            QToolTip::showText(share->mapToGlobal(QPoint(0, share->height())), view->camera.error, share);
        }
    };
    auto restore = [&]() { view->adjust(0, 0, 0, view->direct ? 100 : 85); };
    auto readFraming = [&](QString prefix, double field) -> Framing {
        if (test || check || lensTest)
            return {0, 0, 0, field};
        return {prefs.value(prefix + "pan", 0).toDouble(), prefs.value(prefix + "tilt", 0).toDouble(),
                prefs.value(prefix + "roll", 0).toDouble(), prefs.value(prefix + "fov", field).toDouble()};
    };
    Framing frames[] = {readFraming("", 85), readFraming("lens/", 100)};
    auto remember = [&]() { frames[view->direct] = {view->yaw, view->pitch, view->roll, view->fov}; };
    auto loadFraming = [&](bool lens) {
        QSignalBlocker a(pan), b(tilt), c(fov);
        view->direct = lens;
        pan->setRange(lens ? -100 : -180, lens ? 100 : 180);
        tilt->setRange(lens ? -100 : -90, lens ? 100 : 90);
        pan->setSuffix(lens ? "%" : "°");
        tilt->setSuffix(lens ? "%" : "°");
        pan->setToolTip(lens ? "Position within the available crop, from left to right."
                             : "Horizontal angle");
        tilt->setToolTip(lens ? "Position within the available crop, from bottom to top."
                              : "Vertical angle");
        fov->setRange(lens ? 25 : 35, lens ? 100 : 115);
        fov->setToolTip(lens ? "100% shows the widest crop that fits at this roll. Dragging at full width "
                               "makes room to pan."
                             : "Horizontal field of view in degrees");
        help->setText(lens ? "Scroll to zoom   ·   Drag to pan   ·   Right-drag to roll" : guide);
        const auto &fr = frames[lens];
        view->adjust(fr.yaw, fr.pitch, fr.roll, fr.fov);
    };
    loadFraming(false);
    QObject::connect(reset, &QPushButton::clicked, restore);
    QObject::connect(pan, &QSpinBox::valueChanged, [&](int x) {
        view->adjust(x, view->pitch, view->roll, view->panField(x - view->yaw, 0));
    });
    QObject::connect(tilt, &QSpinBox::valueChanged, [&](int x) {
        view->adjust(view->yaw, x, view->roll, view->panField(0, x - view->pitch));
    });
    QObject::connect(roll, &QSpinBox::valueChanged,
                     [&](int x) { view->adjust(view->yaw, view->pitch, x, view->fov); });
    QObject::connect(fov, &QSlider::valueChanged,
                     [&](int x) { view->adjust(view->yaw, view->pitch, view->roll, x); });
    QSize regular(1120 + panelWidth(), 630 + top->sizeHint().height() + bottom->sizeHint().height());
    regular = regular.boundedTo(window.screen()->availableGeometry().size() - QSize(12, 40));
    window.resize(regular);
    auto showBars = [&](bool on) {
        if (on == top->parentWidget()->isVisible() && !window.isFullScreen())
            return;
        if (!on && top->parentWidget()->isVisible() && !window.isMaximized() && !window.isFullScreen())
            regular = window.size();
        if (window.isFullScreen() || window.isMaximized())
            window.showNormal();
        top->parentWidget()->setVisible(on);
        bottom->parentWidget()->setVisible(on);
        panel->setVisible(on && imageButton->isChecked());
        if (on)
            window.resize(regular);
        else {
            int n = std::clamp((regular.width() - panelWidth()) / 16, 47, 120);
            window.resize(n * 16, n * 9);
        }
    };
    auto toggle = [&]() { showBars(!top->parentWidget()->isVisible()); };
    view->full = [&]() {
        if (window.isFullScreen())
            showBars(true);
        else {
            showBars(false);
            window.showFullScreen();
        }
    };
    QObject::connect(clean, &QPushButton::clicked, toggle);
    auto key = [&](QString k, auto action) {
        auto shortcut = new QShortcut(QKeySequence(k), &window);
        QObject::connect(shortcut, &QShortcut::activated, action);
    };
    key("L", levelView);
    key("I", [&]() {
        if (top->parentWidget()->isVisible())
            imageButton->click();
    });
    key("C", toggle);
    key("Esc", [&]() { showBars(true); });
    key("F", view->full);
    key("R", restore);
    key("Ctrl+Q", [&]() { window.close(); });
    CameraInput input;
    QTimer poll, timer;
    poll.setTimerType(Qt::PreciseTimer);
    timer.setSingleShot(true);
    QElapsedTimer time;
    const auto released = QStringLiteral(
        "Camera released\n\nIn OBS, add Video Capture Device (V4L2) and select Insta360 X4 for the "
        "panorama.\nFor the flat view, click Share to apps and select X4 View in OBS.");
    auto stop = [&](const QString &text) {
        poll.stop();
        timer.stop();
        view->publish = false;
        panel->setCamera({});
        input.close();
        view->clear();
        off->setChecked(true);
        state->setText("Offline");
        state->setStyleSheet("color:#c0cbd4");
        msg->setText(text);
        msg->show();
        clean->setEnabled(false);
        bottom->parentWidget()->setEnabled(false);
        if (!top->parentWidget()->isVisible() && !check && !window.isHidden())
            showBars(true);
    };
    view->error = [&](QString s) {
        qWarning() << s;
        QTimer::singleShot(0, &window, [&, s]() {
            stop(s);
            if (check || test)
                app.exit(2);
        });
    };
    auto switchMode = [&](int mode) {
        if (mode == Off) {
            stop(released);
            return;
        }
        modes->button(mode)->setChecked(true);
        view->publish = mode == Share;
        if (!view->publish)
            view->camera.stop();
        if (input.running()) {
            if (!view->publish)
                state->setText("●  Preview");
            return;
        }
        QDir devices("/dev/v4l/by-id");
        auto list = devices.entryList({"*Insta360_X4*-video-index0"}, QDir::System | QDir::Files);
        if (list.isEmpty()) {
            stop("Connect the X4 in Webcam Mode, then select Preview only or Share to apps.");
            return;
        }
        if (!input.open(devices.absoluteFilePath(list.first()), view->inputSize())) {
            stop("The X4 is unavailable in PipeWire. Check Webcam Mode and try again.");
            return;
        }
        panel->setCamera(devices.absoluteFilePath(list.first()));
        msg->setText("Opening Insta360 X4…");
        msg->show();
        state->setText("Connecting…");
        clean->setEnabled(true);
        bottom->parentWidget()->setEnabled(true);
        poll.start(8);
        timer.start(8500);
    };
    auto setSource = [&](int index) {
        const int mode = modes->checkedId();
        const bool running = input.running();
        if (running) {
            poll.stop();
            timer.stop();
            panel->setCamera({});
            input.close();
            view->clear();
        }
        remember();
        loadFraming(index == 1);
        view->setCursor(Qt::OpenHandCursor);
        bottom->parentWidget()->setEnabled(mode != Off);
        if (running)
            switchMode(mode);
    };
    QObject::connect(source, &QComboBox::currentIndexChanged, setSource);
    QObject::connect(modes, &QButtonGroup::idClicked, switchMode);
    QObject::connect(&timer, &QTimer::timeout, [&]() {
        stop("No video frames received. Release the physical X4 in other apps and try again.");
    });

    int stage = 1;
    QObject::connect(&poll, &QTimer::timeout, [&]() {
        QImage img;
        if (!input.poll(img)) {
            stop("Cannot open this X4 feed. Close direct X4 captures first, then select Share to apps.");
            return;
        }
        if (img.size() != view->inputSize())
            return;
        timer.start(5000);
        if (!msg->isHidden()) {
            msg->hide();
            state->setText("●  Preview");
            state->setStyleSheet("color:#8fdfbf");
            time.start();
        }
        view->frame(img);
        if (lensTest) {
            if (view->presented >= stage * 35) {
                qInfo() << "Tested input" << view->inputSize() << view->presented;
                if (stage++ == 3) {
                    off->click();
                    app.exit(0);
                } else
                    source->setCurrentIndex(1 - source->currentIndex());
            }
        }
        if (check && view->presented == 10)
            window.hide();
        if (check && view->presented >= 110) {
            const bool streaming = view->camera.sent >= 109 && view->camera.hasV4l() &&
                                   view->camera.hasPipeWire() && window.isHidden();
            qInfo() << "Shared" << view->camera.sent << "frames in" << time.elapsed() << "ms";
            preview->click();
            bool previewing = input.running() && !view->camera.running() && !view->publish;
            off->click();
            bool idle = !input.running() && !view->camera.running() && !poll.isActive();
            qInfo() << "Streaming:" << streaming << "Preview only:" << previewing << "Released:" << idle;
            app.exit(streaming && previewing && idle ? 0 : 4);
        }
    });
    window.show();
    if (test) {
        preview->setChecked(true);
        state->setText("●  Preview");
        msg->hide();
        QImage chart(2880, 1440, QImage::Format_RGB32);
        for (int y = 0; y < 1440; y++) {
            auto p = reinterpret_cast<QRgb *>(chart.scanLine(y));
            for (int x = 0; x < 2880; x++)
                p[x] = qRgb(x * 255 / 2880, y * 255 / 1440, 100);
        }
        view->frame(chart);
        QTimer::singleShot(450, [&, chart]() {
            bool ok = true;
            auto verify = [&](double y, double p, double r, double f) {
                view->adjust(y, p, r, f);
                auto img = view->grabFramebuffer();
                if (img.isNull()) {
                    ok = false;
                    return;
                }
                QColor c = img.pixelColor(img.width() / 2, img.height() / 2);
                ok = ok && std::abs(c.red() - (.5 + y / 360.) * 255) < 3 &&
                     std::abs(c.green() - (.5 - p / 180.) * 255) < 3;
                qInfo() << "Pan, tilt, roll, field" << y << p << r << f << "center RGB" << c.red()
                        << c.green() << c.blue();
            };
            verify(0, 0, 0, 85);
            panel->setAdjustment(Grade::Exposure, 10);
            auto bright = view->grabFramebuffer();
            int red = bright.pixelColor(bright.width() / 2, bright.height() / 2).red();
            qInfo() << "Digital exposure +1 EV, red" << red;
            ok = ok && red > 168 && red < 180;
            panel->toggleBypass();
            verify(0, 0, 0, 85);
            panel->resetSoftware();
            verify(90, 30, 0, 70);
            verify(-145, -45, 45, 100);
            bank->setValue(14);
            ok = ok && view->roll == 14 && roll->value() == 14;
            QMouseEvent down(QEvent::MouseButtonPress, QPointF(100, 100), QPointF(100, 100),
                             Qt::RightButton, Qt::RightButton, Qt::NoModifier);
            QMouseEvent move(QEvent::MouseMove, QPointF(140, 100), QPointF(140, 100), Qt::NoButton,
                             Qt::RightButton, Qt::NoModifier);
            QApplication::sendEvent(view, &down);
            QApplication::sendEvent(view, &move);
            ok = ok && view->roll == 24 && bank->value() == 24;
            QWheelEvent fine(QPointF(140, 100), QPointF(140, 100), {}, QPoint(0, 120), Qt::NoButton,
                             Qt::ShiftModifier, Qt::NoScrollPhase, false);
            QApplication::sendEvent(view, &fine);
            ok = ok && view->roll == 25;
            level->click();
            ok = ok && view->roll == 0 && view->yaw == -145 && view->pitch == -45 && view->fov == 100;
            if (qEnvironmentVariableIsSet("X4_TEST_UI"))
                window.grab().save("synthetic-ui.png");
            toggle();
            ok = ok && view->size().width() * 9 == view->size().height() * 16;
            toggle();
            restore();
            source->setCurrentIndex(1);
            view->frame(chart.scaled(1920, 1080));
            auto lensImage = view->grabFramebuffer();
            auto left = lensImage.pixelColor(lensImage.width() / 4, lensImage.height() / 4);
            ok = ok && std::abs(left.red() - 64) < 4 && std::abs(left.green() - 64) < 4;
            panel->setAdjustment(Grade::Saturation, -100);
            auto mono = view->grabFramebuffer();
            auto pixel = mono.pixelColor(mono.width() / 4, mono.height() / 4);
            qInfo() << "Monochrome" << pixel;
            ok = ok && pixel.red() == pixel.blue() && pixel.red() == pixel.green() && pixel.red() > 55;
            panel->resetSoftware();
            ok = ok && view->grabFramebuffer() == lensImage;
            ok = ok && bank->isEnabled() && fov->isEnabled() && fov->value() == 100;
            QWheelEvent zoom(QPointF(140, 100), QPointF(140, 100), {}, QPoint(0, 120), Qt::NoButton,
                             Qt::NoModifier, Qt::NoScrollPhase, false);
            QApplication::sendEvent(view, &zoom);
            ok = ok && fov->value() == 97;
            QApplication::sendEvent(view, &down);
            QApplication::sendEvent(view, &move);
            QApplication::sendEvent(view, &fine);
            ok = ok && bank->value() == 11;
            level->click();
            ok = ok && view->roll == 0 && fov->value() == 97;
            fov->setValue(50);
            pan->setValue(100);
            tilt->setValue(-100);
            auto sample = [&](double x, double y) {
                auto img = view->grabFramebuffer();
                return img.pixelColor(int(img.width() * x), int(img.height() * y));
            };
            auto corner = sample(.5, .5);
            qInfo() << "Lens crop center" << corner;
            ok = ok && std::abs(corner.red() - 191) < 3 && std::abs(corner.green() - 191) < 3;
            reset->click();
            bank->setValue(90);
            auto rotated = sample(.75, .5);
            qInfo() << "Lens 90 degrees, right midpoint" << rotated;
            ok = ok && std::abs(rotated.red() - 127) < 3 && std::abs(rotated.green() - 64) < 3;
            if (qEnvironmentVariableIsSet("X4_TEST_UI"))
                window.grab().save("synthetic-lens.png");
            source->setCurrentIndex(0);
            ok = ok && view->roll == 0 && view->fov == 85 && pan->suffix() == "°";
            source->setCurrentIndex(1);
            ok = ok && view->roll == 90 && view->fov == 100 && pan->suffix() == "%";
            reset->click();
            QMouseEvent press(QEvent::MouseButtonPress, QPointF(120, 120), QPointF(120, 120),
                              Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
            QMouseEvent drag(QEvent::MouseMove, QPointF(105, 135), QPointF(105, 135), Qt::NoButton,
                             Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(view, &press);
            QApplication::sendEvent(view, &drag);
            ok = ok && view->fov == 90 && view->yaw > 0 && view->pitch > 0;
            reset->click();
            ok = ok && view->grabFramebuffer() == lensImage;
            qInfo() << "Framing tests passed" << ok;
            app.exit(ok ? 0 : 1);
        });
    } else {
        const int previous =
            prefs.value("mode", prefs.value("webcam", false).toBool() ? Share : Off).toInt();
        const bool tryLens =
            app.arguments().contains("--lens-preview") || app.arguments().contains("--lens-test");
        source->setCurrentIndex(tryLens ? 1
                                : check ? 0
                                        : (prefs.value("lens1080", false).toBool() ? 1 : 0));
        const int initial = tryLens ? Preview : check ? Share : std::clamp(previous, int(Off), int(Share));
        switchMode(initial);
    }
    if (check || test || app.arguments().contains("--lens-test"))
        QTimer::singleShot(17000, &window, [&]() { app.exit(3); });
    int ret = app.exec();
    if (!test && !check && !app.arguments().contains("--lens-test")) {
        panel->save(prefs);
        prefs.setValue("image/visible", imageButton->isChecked());
        prefs.setValue("lens1080", view->direct);
        prefs.setValue("mode", modes->checkedId());
        prefs.remove("webcam");
        remember();
        auto saveFraming = [&](QString prefix, const Framing &fr) {
            prefs.setValue(prefix + "pan", fr.yaw);
            prefs.setValue(prefix + "tilt", fr.pitch);
            prefs.setValue(prefix + "roll", fr.roll);
            prefs.setValue(prefix + "fov", fr.fov);
        };
        saveFraming("", frames[0]);
        saveFraming("lens/", frames[1]);
    }
    stop("");
    return ret;
}
