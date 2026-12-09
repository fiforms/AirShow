#pragma once
#include <QImage>
#include <cstring>
#include <memory>

namespace airshow {

// A decoded planar 4:2:0 (I420) video frame for the renderer, which converts it to
// RGB on the GPU.
//
// Each 8-bit plane is stored packed four samples to an RGBA8888 pixel (plane width
// rounded up to a multiple of four): Qt uploads that format as is, while it expands
// anything else (an 8-bit grayscale QImage becomes RGBA on the CPU, on every frame),
// and the shader picks the sample out of the texel's four channels.
struct YuvFrame {
    int    width = 0, height = 0;   // luma size; u and v are (width+1)/2 x (height+1)/2
    QImage y, u, v;                 // packed planes, see above
    bool   bt709     = true;        // BT.709 coefficients, else BT.601
    bool   fullRange = false;       // 0-255 samples, else 16-235 (luma) / 16-240 (chroma)
    int    rotation  = 0;           // degrees clockwise to turn the picture for display: 0/90/180/270

    // Allocates a plane of w x h samples (padding bytes are left unset: never sampled).
    static QImage allocPlane(int w, int h) {
        return QImage((w + 3) / 4, h, QImage::Format_RGBA8888_Premultiplied);
    }
    // Copies h rows of w samples from src (with the given stride) into the plane.
    static void copyPlane(QImage& plane, const uchar* src, int stride, int w, int h) {
        for (int row = 0; row < h; ++row)
            std::memcpy(plane.scanLine(row), src + size_t(row) * stride, size_t(w));
    }

    bool isNull() const { return width <= 0 || height <= 0 || y.isNull() || u.isNull() || v.isNull(); }
};

using YuvFramePtr = std::shared_ptr<const YuvFrame>;

} // namespace airshow
