#include "ui/VideoFrameSink.h"
#include <QSGGeometryNode>
#include <QSGMaterial>
#include <QSGMaterialShader>
#include <QSGSimpleTextureNode>
#include <QSGTexture>
#include <QQuickWindow>
#include <QMetaObject>
#include <QVector4D>
#include <cmath>
#include <cstring>

namespace airshow {

namespace {

// ── I420 → RGB material ───────────────────────────────────────────────────────
// Three R8 plane textures sampled by resources/shaders/yuv.frag.

class YuvMaterial : public QSGMaterial {
public:
    YuvMaterial() { setFlag(Blending, false); }
    ~YuvMaterial() override { deleteTextures(); }

    QSGMaterialType* type() const override { static QSGMaterialType t; return &t; }
    QSGMaterialShader* createShader(QSGRendererInterface::RenderMode) const override;

    void deleteTextures() {
        for (QSGTexture*& t : tex) { delete t; t = nullptr; }
    }

    QSGTexture* tex[3] = {nullptr, nullptr, nullptr};
    QMatrix4x4  yuvToRgb;
    QVector4D   dims;            // luma w, h, chroma w, h
    float       linearLuma = 0;
};

class YuvShader : public QSGMaterialShader {
public:
    YuvShader() {
        setShaderFileName(VertexStage,   QStringLiteral(":/airshow/shaders/yuv.vert.qsb"));
        setShaderFileName(FragmentStage, QStringLiteral(":/airshow/shaders/yuv.frag.qsb"));
    }

    // std140: mat4 qt_Matrix @0, mat4 yuvToRgb @64, vec4 dims @128, float qt_Opacity @144,
    // float linearLuma @148
    bool updateUniformData(RenderState& state, QSGMaterial* newMaterial,
                           QSGMaterial*) override {
        QByteArray* buf = state.uniformData();
        if (state.isMatrixDirty())
            std::memcpy(buf->data(), state.combinedMatrix().constData(), 64);
        auto* m = static_cast<YuvMaterial*>(newMaterial);
        std::memcpy(buf->data() + 64, m->yuvToRgb.constData(), 64);
        const float d[4] = {m->dims.x(), m->dims.y(), m->dims.z(), m->dims.w()};
        std::memcpy(buf->data() + 128, d, 16);
        if (state.isOpacityDirty()) {
            const float o = state.opacity();
            std::memcpy(buf->data() + 144, &o, 4);
        }
        std::memcpy(buf->data() + 148, &m->linearLuma, 4);
        return true;
    }

    void updateSampledImage(RenderState& state, int binding, QSGTexture** texture,
                            QSGMaterial* newMaterial, QSGMaterial*) override {
        if (binding < 1 || binding > 3) return;
        QSGTexture* t = static_cast<YuvMaterial*>(newMaterial)->tex[binding - 1];
        if (!t) return;
        // Uploads the plane's pixels (a new QSGTexture holds them until here).
        t->commitTextureOperations(state.rhi(), state.resourceUpdateBatch());
        *texture = t;
    }
};

QSGMaterialShader* YuvMaterial::createShader(QSGRendererInterface::RenderMode) const
{
    return new YuvShader;
}

// Matrix acting on (y, u, v, 1) that undoes the range scaling and offsets and
// applies the YCbCr→RGB coefficients, so the shader is a single mat4 multiply.
QMatrix4x4 yuvMatrix(bool bt709, bool fullRange)
{
    const float kr = bt709 ? 0.2126f : 0.299f;
    const float kb = bt709 ? 0.0722f : 0.114f;
    const float kg = 1.0f - kr - kb;
    const float yScale = fullRange ? 1.0f : 255.0f / 219.0f;
    const float cScale = fullRange ? 1.0f : 255.0f / 224.0f;
    const float yOff   = fullRange ? 0.0f : 16.0f / 255.0f;
    const float cOff   = 128.0f / 255.0f;

    // rgb = M3 * (yScale*(y-yOff), cScale*(u-cOff), cScale*(v-cOff))
    const float rv = 2.0f * (1.0f - kr), bu = 2.0f * (1.0f - kb);
    const float gu = -bu * kb / kg,      gv = -rv * kr / kg;
    //            y           u           v
    const float r[3] = {1.0f, 0.0f, rv};
    const float g[3] = {1.0f, gu,   gv};
    const float b[3] = {1.0f, bu,   0.0f};
    const float s[3] = {yScale, cScale, cScale};
    const float o[3] = {yOff, cOff, cOff};

    float m[4][4] = {};   // [row][col]
    const float* rows[3] = {r, g, b};
    for (int i = 0; i < 3; ++i) {
        float off = 0.0f;
        for (int j = 0; j < 3; ++j) {
            m[i][j] = rows[i][j] * s[j];
            off -= rows[i][j] * s[j] * o[j];
        }
        m[i][3] = off;
    }
    m[3][3] = 1.0f;
    return QMatrix4x4(&m[0][0]);   // row-major constructor
}

class YuvNode : public QSGGeometryNode {
public:
    YuvNode() : m_geometry(QSGGeometry::defaultAttributes_TexturedPoint2D(), 4)
    {
        m_geometry.setDrawingMode(QSGGeometry::DrawTriangleStrip);
        setGeometry(&m_geometry);
        setMaterial(&m_material);
    }
    ~YuvNode() override = default;

    // Replace the plane textures (render thread only).
    // dest: where the frame is drawn, to know whether luma needs filtering.
    bool setFrame(QQuickWindow* window, const YuvFrame& f, const QRectF& dest)
    {
        QSGTexture* t[3] = {
            window->createTextureFromImage(f.y, QQuickWindow::TextureIsOpaque),
            window->createTextureFromImage(f.u, QQuickWindow::TextureIsOpaque),
            window->createTextureFromImage(f.v, QQuickWindow::TextureIsOpaque),
        };
        if (!t[0] || !t[1] || !t[2]) {
            for (QSGTexture* x : t) delete x;
            return false;
        }
        for (QSGTexture* x : t) {
            x->setFiltering(QSGTexture::Nearest);   // the shader filters (packed samples)
            x->setHorizontalWrapMode(QSGTexture::ClampToEdge);
            x->setVerticalWrapMode(QSGTexture::ClampToEdge);
        }
        m_material.deleteTextures();
        for (int i = 0; i < 3; ++i) m_material.tex[i] = t[i];
        m_material.yuvToRgb = yuvMatrix(f.bt709, f.fullRange);
        m_material.dims = QVector4D(f.width, f.height, (f.width + 1) / 2, (f.height + 1) / 2);
        // Drawn 1:1, nearest luma is exact; any scaling wants bilinear.
        const bool turned = f.rotation % 180 != 0;
        const int shownW = turned ? f.height : f.width, shownH = turned ? f.width : f.height;
        m_material.linearLuma = (std::abs(dest.width() - shownW) > 0.5 ||
                                 std::abs(dest.height() - shownH) > 0.5) ? 1.0f : 0.0f;
        setRect(dest, f.rotation);
        markDirty(DirtyMaterial);
        return true;
    }

    // The rotation turns the picture by moving the texture coordinates between the
    // corners; the shader is unchanged.
    void setRect(const QRectF& r, int rotation = 0)
    {
        QSGGeometry::updateTexturedRectGeometry(&m_geometry, r, QRectF(0, 0, 1, 1));
        // Corners in strip order: top-left, bottom-left, top-right, bottom-right;
        // the source corner each one shows.
        static const float tc[4][4][2] = {
            {{0, 0}, {0, 1}, {1, 0}, {1, 1}},   //   0
            {{0, 1}, {1, 1}, {0, 0}, {1, 0}},   //  90 clockwise
            {{1, 1}, {1, 0}, {0, 1}, {0, 0}},   // 180
            {{1, 0}, {0, 0}, {1, 1}, {0, 1}},   // 270 clockwise
        };
        const auto& c = tc[((rotation / 90) % 4 + 4) % 4];
        QSGGeometry::TexturedPoint2D* v = m_geometry.vertexDataAsTexturedPoint2D();
        for (int i = 0; i < 4; ++i) { v[i].tx = c[i][0]; v[i].ty = c[i][1]; }
        markDirty(DirtyGeometry);
    }

    bool hasTextures() const { return m_material.tex[0] != nullptr; }

private:
    QSGGeometry m_geometry;
    YuvMaterial m_material;
};

// Largest rect of the frame's aspect ratio centred in dest (letterbox/pillarbox).
QRectF fitRect(QRectF dest, int frameW, int frameH, bool force)
{
    if (force && frameW > 0 && frameH > 0 && dest.width() > 0 && dest.height() > 0) {
        const double frameAr = double(frameW) / double(frameH);
        const double itemAr  = dest.width() / dest.height();
        if (frameAr > itemAr) {
            // Wider frame than item — pillarbox (black bars on sides).
            const double h = dest.width() / frameAr;
            dest.setTop(dest.top() + (dest.height() - h) / 2.0);
            dest.setHeight(h);
        } else {
            // Taller frame than item — letterbox (black bars top/bottom).
            const double w = dest.height() * frameAr;
            dest.setLeft(dest.left() + (dest.width() - w) / 2.0);
            dest.setWidth(w);
        }
    }
    return dest;
}

} // namespace

VideoFrameSink::VideoFrameSink(QQuickItem* parent)
    : QQuickItem(parent)
{
    // Required for QQuickItem to participate in scene graph rendering.
    setFlag(QQuickItem::ItemHasContents, true);
}

void VideoFrameSink::setForceAspectRatio(bool v)
{
    if (m_forceAspectRatio == v) return;
    m_forceAspectRatio = v;
    emit forceAspectRatioChanged();
    update();
}

void VideoFrameSink::pushFrame(const QImage& frame)
{
    {
        QMutexLocker lock(&m_mutex);
        m_pendingFrame = frame;
        m_pendingYuv.reset();
        m_dirty = true;
    }
    // update() must be called on the main/render thread — queue it from the streaming thread.
    QMetaObject::invokeMethod(this, "update", Qt::QueuedConnection);
}

void VideoFrameSink::pushFrame(YuvFramePtr frame)
{
    {
        QMutexLocker lock(&m_mutex);
        m_pendingFrame = QImage();
        m_pendingYuv = std::move(frame);
        m_dirty = true;
    }
    QMetaObject::invokeMethod(this, "update", Qt::QueuedConnection);
}

void VideoFrameSink::clear()
{
    {
        QMutexLocker lock(&m_mutex);
        m_pendingFrame = QImage();
        m_pendingYuv.reset();
        m_dirty   = false;
        m_cleared = true;
    }
    QMetaObject::invokeMethod(this, "update", Qt::QueuedConnection);
}

// The item's node is a plain QSGNode holding one child: a texture node for RGBA
// frames or a YuvNode for I420 ones. A frame of the other kind replaces the child.
QSGNode* VideoFrameSink::updatePaintNode(QSGNode* oldNode, UpdatePaintNodeData*)
{
    QImage frame;
    YuvFramePtr yuv;
    {
        QMutexLocker lock(&m_mutex);
        if (m_cleared && !m_dirty) {
            // Draw nothing, but keep the node and its texture alive: the render
            // thread may still draw the previous frame's batch, and deleting the
            // texture under it crashes (QSGTexture::setFiltering on freed memory).
            // The texture is replaced by the next frame's.
            m_cleared = false;
            if (oldNode && oldNode->firstChild()) {
                QSGNode* c = oldNode->firstChild();
                if (m_childIsYuv) static_cast<YuvNode*>(c)->setRect(QRectF());
                else static_cast<QSGSimpleTextureNode*>(c)->setRect(QRectF());
            }
            m_drawnWidth = m_drawnHeight = 0;
            return oldNode;
        }
        m_cleared = false;
        if (!m_dirty || (m_pendingFrame.isNull() && !m_pendingYuv)) {
            // No new frame, but the item may have been resized or turned (the
            // rotation controls swap its width and height): fit the frame
            // already shown to the new bounds.
            if (oldNode && oldNode->firstChild() && m_drawnWidth > 0 && m_drawnHeight > 0) {
                const QRectF dest = fitRect(boundingRect(), m_drawnWidth, m_drawnHeight,
                                            m_forceAspectRatio);
                QSGNode* c = oldNode->firstChild();
                if (m_childIsYuv) static_cast<YuvNode*>(c)->setRect(dest, m_drawnRotation);
                else static_cast<QSGSimpleTextureNode*>(c)->setRect(dest);
            }
            return oldNode;
        }
        frame = m_pendingFrame;
        yuv   = m_pendingYuv;
        m_dirty = false;
    }

    QSGNode* root = oldNode ? oldNode : new QSGNode;
    QSGNode* child = root->firstChild();

    if (yuv) {
        if (yuv->isNull()) return root;
        // Both kinds are geometry nodes: tell them apart by what the item last drew.
        auto* node = (child && m_childIsYuv) ? static_cast<YuvNode*>(child) : nullptr;
        if (child && !node) {
            auto* old = static_cast<QSGSimpleTextureNode*>(child);
            root->removeChildNode(old);
            delete old->texture();
            delete old;
            child = nullptr;
        }
        if (!node) {
            node = new YuvNode;
            root->appendChildNode(node);
        }
        m_childIsYuv = true;
        const bool turned = yuv->rotation % 180 != 0;
        const QRectF dest = fitRect(boundingRect(), turned ? yuv->height : yuv->width,
                                    turned ? yuv->width : yuv->height, m_forceAspectRatio);
        if (!node->setFrame(window(), *yuv, dest)) {
            if (node->hasTextures()) return root;  // keep showing the old frame
            root->removeChildNode(node);
            delete node;
            m_drawnWidth = m_drawnHeight = 0;
            return root;
        }
        m_drawnWidth    = turned ? yuv->height : yuv->width;
        m_drawnHeight   = turned ? yuv->width : yuv->height;
        m_drawnRotation = yuv->rotation;
        return root;
    }

    auto* node = (child && !m_childIsYuv) ? static_cast<QSGSimpleTextureNode*>(child) : nullptr;
    if (child && !node) {
        auto* old = static_cast<YuvNode*>(child);
        root->removeChildNode(old);
        delete old;
        child = nullptr;
    }
    if (!node) {
        node = new QSGSimpleTextureNode();
        node->setFiltering(QSGTexture::Linear);
        node->setOwnsTexture(false);  // We manage texture lifetime explicitly below.
        root->appendChildNode(node);
    }
    m_childIsYuv = false;

    // Create the new texture first: if that fails, keep showing the old one
    // rather than leaving the node with a null/freed texture.
    QSGTexture* tex = window()->createTextureFromImage(frame,
        QQuickWindow::TextureIsOpaque);
    if (!tex) {
        if (node->texture()) return root;
        root->removeChildNode(node);  // brand-new node with nothing to show
        delete node;
        m_drawnWidth = m_drawnHeight = 0;
        return root;
    }
    // Delete the old texture before replacing (safe — we're on the render thread).
    delete node->texture();
    node->setTexture(tex);
    node->setRect(fitRect(boundingRect(), frame.width(), frame.height(), m_forceAspectRatio));
    m_drawnWidth    = frame.width();
    m_drawnHeight   = frame.height();
    m_drawnRotation = 0;
    return root;
}

} // namespace airshow
