#pragma once

#include <QDebug>
#include <gst/app/gstappsrc.h>

// A native PipeWire source can fan out frames to several camera clients.
// Keep the queue short even when no client has subscribed.
class PipeWireCamera {
    GstElement *pipeline = nullptr;
    GstElement *source = nullptr;
    GstBus *bus = nullptr;

  public:
    PipeWireCamera() = default;
    PipeWireCamera(const PipeWireCamera &) = delete;
    PipeWireCamera &operator=(const PipeWireCamera &) = delete;
    ~PipeWireCamera() { stop(); }
    bool running() const { return pipeline != nullptr; }
    bool start(int width, int height) {
        gst_init(nullptr, nullptr);
        pipeline = gst_pipeline_new("x4-publish");
        source = gst_element_factory_make("appsrc", "reframed-video");
        auto sink = gst_element_factory_make("pipewiresink", "webcam");
        auto bridge = gst_element_factory_make("identity", "owned-buffers");
        if (!source || !sink || !bridge) {
            if (bridge)
                gst_object_unref(bridge);
            if (source)
                gst_object_unref(source);
            if (sink)
                gst_object_unref(sink);
            stop();
            return false;
        }
        // appsrc already has complete frames. Avoid negotiating the sink's
        // device buffer pool for those independently allocated buffers.
        g_object_set(bridge, "drop-allocation", TRUE, nullptr);
        gst_bin_add_many(GST_BIN(pipeline), source, bridge, sink, nullptr);
        auto caps = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, "YUY2", "width", G_TYPE_INT,
                                        width, "height", G_TYPE_INT, height, "framerate", GST_TYPE_FRACTION,
                                        30, 1, nullptr);
        g_object_set(source, "caps", caps, "is-live", TRUE, "do-timestamp", TRUE, "format", GST_FORMAT_TIME,
                     "leaky-type", GST_APP_LEAKY_TYPE_DOWNSTREAM, "max-buffers", guint64(2), "max-bytes",
                     guint64(0), nullptr);
        gst_caps_unref(caps);
        auto props = gst_structure_new("props", "media.class", G_TYPE_STRING, "Video/Source", "media.role",
                                       G_TYPE_STRING, "Camera", "node.name", G_TYPE_STRING,
                                       "x4-view.camera", "node.description", G_TYPE_STRING, "X4 View",
                                       "priority.session", G_TYPE_STRING, "500", nullptr);
        gst_util_set_object_arg(G_OBJECT(sink), "mode", "provide");
        g_object_set(sink, "sync", FALSE, "stream-properties", props, "client-name", "X4 View", nullptr);
        gst_structure_free(props);
        bus = gst_element_get_bus(pipeline);
        if (!gst_element_link_many(source, bridge, sink, nullptr) ||
            gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
            stop();
            return false;
        }
        return true;
    }
    void send(const QByteArray &data) {
        if (!pipeline)
            return;
        if (auto msg = gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR)) {
            GError *err = nullptr;
            gst_message_parse_error(msg, &err, nullptr);
            if (err) {
                qWarning() << "PipeWire:" << err->message;
                g_error_free(err);
            }
            gst_message_unref(msg);
            stop();
            return;
        }
        auto buffer = gst_buffer_new_allocate(nullptr, data.size(), nullptr);
        gst_buffer_fill(buffer, 0, data.constData(), data.size());
        GST_BUFFER_DURATION(buffer) = GST_SECOND / 30;
        if (gst_app_src_push_buffer(GST_APP_SRC(source), buffer) != GST_FLOW_OK)
            stop();
    }
    void stop() {
        if (!pipeline)
            return;
        gst_element_set_state(pipeline, GST_STATE_NULL);
        if (bus)
            gst_object_unref(bus);
        gst_object_unref(pipeline);
        pipeline = nullptr;
        source = nullptr;
        bus = nullptr;
    }
};
