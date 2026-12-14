#pragma once
#include <QDebug>
#include <QFileInfo>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <gst/app/gstappsink.h>

// Ask PipeWire for the selected X4 feed by device path, never the default camera.
// This lets other PipeWire clients subscribe to the same capture session.
class CameraInput {
    GstElement *pipeline = nullptr;
    GstAppSink *sink = nullptr;
    GstBus *bus = nullptr;
    static GstElement *findSource(const QString &path) {
        // Resolve the current PipeWire serial on every connection, including
        // after unplug/replug. The serial cannot silently follow another camera.
        QProcess discovery;
        discovery.start("/usr/bin/pw-dump", {"-N", "v4l2_input.*"});
        if (!discovery.waitForFinished(1500) || discovery.exitCode() != 0)
            return nullptr;
        auto nodes = QJsonDocument::fromJson(discovery.readAllStandardOutput()).array();
        for (const auto &entry : nodes) {
            auto props = entry.toObject()["info"].toObject()["props"].toObject();
            if (props["api.v4l2.path"].toString() != path ||
                props["media.class"].toString() != "Video/Source")
                continue;
            auto serial = props["object.serial"].toInteger(-1);
            if (serial < 0)
                continue;
            auto source = gst_element_factory_make("pipewiresrc", "x4-source");
            if (source)
                g_object_set(source, "target-object", QByteArray::number(serial).constData(), "client-name",
                             "X4 View", nullptr);
            return source;
        }
        return nullptr;
    }

  public:
    CameraInput() = default;
    CameraInput(const CameraInput &) = delete;
    CameraInput &operator=(const CameraInput &) = delete;
    ~CameraInput() { close(); }
    bool running() const { return pipeline != nullptr; }
    bool open(const QString &byId, QSize size) {
        close();
        gst_init(nullptr, nullptr);
        QString path = QFileInfo(byId).canonicalFilePath();
        if (path.isEmpty())
            return false;
        auto source = findSource(path);
        if (!source)
            return false;
        auto consumer = gst_element_factory_make("appsink", "x4-sink");
        if (!consumer) {
            gst_object_unref(source);
            return false;
        }
        sink = GST_APP_SINK(consumer);
        pipeline = gst_pipeline_new("x4-input");
        bus = gst_element_get_bus(pipeline);
        gst_bin_add_many(GST_BIN(pipeline), source, consumer, nullptr);
        auto caps =
            gst_caps_new_simple("image/jpeg", "width", G_TYPE_INT, size.width(), "height", G_TYPE_INT,
                                size.height(), "framerate", GST_TYPE_FRACTION, 30, 1, nullptr);
        gst_app_sink_set_caps(sink, caps);
        gst_caps_unref(caps);
        g_object_set(consumer, "sync", FALSE, "max-buffers", guint(1), "drop", TRUE, "wait-on-eos", FALSE,
                     nullptr);
        if (!gst_element_link(source, consumer) ||
            gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
            close();
            return false;
        }
        return true;
    }
    bool poll(QImage &image) {
        if (!pipeline)
            return false;
        if (auto message = gst_bus_pop_filtered(bus, GstMessageType(GST_MESSAGE_ERROR | GST_MESSAGE_EOS))) {
            if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR) {
                GError *err = nullptr;
                gst_message_parse_error(message, &err, nullptr);
                if (err) {
                    qWarning() << "X4 input:" << err->message;
                    g_error_free(err);
                }
            }
            gst_message_unref(message);
            return false;
        }
        auto sample = gst_app_sink_try_pull_sample(sink, 0);
        if (!sample)
            return true;
        auto buffer = gst_sample_get_buffer(sample);
        GstMapInfo info{};
        if (buffer && gst_buffer_map(buffer, &info, GST_MAP_READ)) {
            image = QImage::fromData(info.data, info.size, "JPEG");
            gst_buffer_unmap(buffer, &info);
        }
        gst_sample_unref(sample);
        return true;
    }
    void close() {
        if (!pipeline)
            return;
        gst_element_set_state(pipeline, GST_STATE_NULL);
        gst_object_unref(bus);
        gst_object_unref(pipeline);
        bus = nullptr;
        pipeline = nullptr;
        sink = nullptr;
    }
};
