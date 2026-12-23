#pragma once
#include <QQuickItem>
#include <QImage>
#include <QMutex>
#include <QtQml/qqmlregistration.h>
#include "pipeline/YuvFrame.h"

namespace airshow {

// Custom QQuickItem that receives raw video frames from GStreamer's appsink
// and renders them via Qt's scene graph: RGBA frames as a plain texture
// (QSGSimpleTextureNode), I420 frames as three R8 plane textures converted to RGB
// by a fragment shader (the CPU never touches the colour conversion).
//
// Thread safety: pushFrame() is called from GStreamer's streaming thread.
// updatePaintNode() is called from Qt's render thread. A mutex protects the
// pending frame. This avoids all GStreamer GL context sharing complexity.
class VideoFrameSink : public QQuickItem {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(bool forceAspectRatio READ forceAspectRatio WRITE setForceAspectRatio
               NOTIFY forceAspectRatioChanged)

public:
    explicit VideoFrameSink(QQuickItem* parent = nullptr);

    bool forceAspectRatio() const { return m_forceAspectRatio; }
    void setForceAspectRatio(bool v);

    // Push a decoded video frame from any thread (GStreamer streaming thread).
    void pushFrame(const QImage& frame);
    void pushFrame(YuvFramePtr frame);

    // Forget the last frame, so nothing is drawn until the next pushFrame().
    // Called when a session ends: otherwise the next session briefly shows the
    // previous sender's last frame before its own first one arrives.
    Q_INVOKABLE void clear();

signals:
    void forceAspectRatioChanged();

protected:
    QSGNode* updatePaintNode(QSGNode* oldNode, UpdatePaintNodeData*) override;

private:
    QMutex m_mutex;
    QImage m_pendingFrame;
    YuvFramePtr m_pendingYuv;   // when set, wins over m_pendingFrame
    bool   m_dirty            = false;
    bool   m_cleared          = false;  // clear() pending for the render thread
    bool   m_childIsYuv       = false;  // render thread: kind of node in the scene graph
    // Render thread: size (as displayed, after rotation) and rotation of the frame the
    // child node shows, so it can be fitted again when the item is resized.
    int    m_drawnWidth       = 0;
    int    m_drawnHeight      = 0;
    int    m_drawnRotation    = 0;
    bool   m_forceAspectRatio = true;
};

} // namespace airshow
