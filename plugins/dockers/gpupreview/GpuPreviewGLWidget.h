/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef GPU_PREVIEW_GL_WIDGET_H
#define GPU_PREVIEW_GL_WIDGET_H

#include <QOpenGLWidget>
#include <QOpenGLExtraFunctions>
#include <QOpenGLShaderProgram>
#include <QOpenGLVertexArrayObject>
#include <QOpenGLBuffer>
#include <QOpenGLFramebufferObject>
#include <QPointer>
#include <QRectF>
#include <QHash>
#include <QTimer>
#include <QVector>
#include <memory>

#include <kis_canvas2.h>
#include <kis_node.h>
#include <kis_paint_device.h>
#include <kis_signal_compressor.h>

enum class GpuPreviewFilter {
    Normal = 0,
    LabL,
    HsvS,
    HsvV,
    HsvH1,
    HsvH2,
    HsvH3,
    HsvHColor,
    FourSplit,
    FourSplitAlt,
    FourSplitAltLadder,
    Ntsc,
    WaveletSheet,
    WaveletBase,
    WaveletCoarse,
    WaveletMid,
    WaveletFine,
    Distance1,
    Distance2,
    Distance3,
    Distance4,
    Kuwahara4,
    Posterize,
    LocalContrastLce,
    CartoonMid,
    Count
};

struct GpuPreviewHistogramData {
    static constexpr int Bins = 64;
    float v[Bins] = {};
    float s[Bins] = {};
    float h[Bins] = {};
    bool valid = false;
};

struct GpuPreviewLockState {
    QRectF imageRect;
    bool mirrored = false;
};

class GpuPreviewGLWidget : public QOpenGLWidget, protected QOpenGLExtraFunctions
{
    Q_OBJECT
public:
    explicit GpuPreviewGLWidget(QWidget *parent = nullptr);
    ~GpuPreviewGLWidget() override;

    void setCanvas(KisCanvas2 *canvas);

    void setFilter(GpuPreviewFilter filter);
    GpuPreviewFilter filter() const { return m_filter; }

    void setGreyscale(bool grey);
    bool greyscale() const { return m_greyscale; }

    void setFlipOverride(bool flip);
    bool flipOverride() const { return m_flipOverride; }
    void toggleFlipOverride();

    void setRotationSteps(int steps);
    int rotationSteps() const { return m_rotationSteps; }
    void rotateClockwise();

    void setLocked(bool locked);
    bool isLocked() const { return m_locked; }
    void toggleLock();

    void setHistogramEnabled(bool enabled);
    bool histogramEnabled() const { return m_histogramEnabled; }

    bool canPlayAnimation() const;
    bool isAnimationPlaying() const { return m_animPlaying; }
    void setAnimationPlaying(bool playing);
    void toggleAnimationPlayback();

    void requestRefresh();

    static QString filterName(GpuPreviewFilter f);
    static GpuPreviewFilter filterFromName(const QString &name);

Q_SIGNALS:
    void lockChanged(bool locked);
    void flipChanged(bool flipped);
    void rotationChanged(int steps);
    void histogramUpdated(const GpuPreviewHistogramData &data);
    void playingChanged(bool playing);
    void playableChanged(bool playable);

protected:
    void initializeGL() override;
    void paintGL() override;
    void resizeGL(int w, int h) override;
    void mousePressEvent(QMouseEvent *event) override;
    void showEvent(QShowEvent *event) override;

private Q_SLOTS:
    void slotImageUpdated(const QRect &rc);
    void slotCanvasStateChanged();
    void slotTriggerUpdate();
    void slotAnimTick();

private:
    QString currentDocumentKey() const;
    QRectF computeViewImageRect(bool &outMirrored) const;
    float distanceScaleForFilter() const;
    bool filterNeedsWavelet() const;
    bool animFrameRange(int &outStart, int &outEnd) const;
    void updatePlayableState();
    void compositeNodeAtTime(KisNodeSP node, KisPaintDeviceSP dst, const QRect &rect, int time);

    void ensureFbo(std::unique_ptr<QOpenGLFramebufferObject> &fbo, int w, int h,
                   GLenum internalFormat = GL_RGBA8);
    void buildShaders();
    void renderTilesToBaseFbo(const QRectF &viewRect, bool mirrored, int fboW, int fboH);
    void renderAnimFrameToBaseFbo(int frame, const QRectF &viewRect, bool mirrored, int fboW, int fboH);
    void runWaveletPasses(int fboW, int fboH);
    void computeHistogramFromBaseFbo();
    void drawQuad(float x0, float y0, float x1, float y1,
                  float u0, float v0, float u1, float v1);

    QPointer<KisCanvas2> m_canvas;
    KisSignalCompressor m_updateCompressor;
    KisSignalCompressor m_viewChangeCompressor;

    GpuPreviewFilter m_filter = GpuPreviewFilter::Normal;
    bool m_greyscale = false;
    bool m_flipOverride = false;
    int m_rotationSteps = 0; // 0..3 (quarter turns CW)
    bool m_locked = false;
    bool m_histogramEnabled = false;
    QHash<QString, GpuPreviewLockState> m_lockedViews;

    bool m_glInitialized = false;
    GLuint m_tileSampler = 0;
    GLuint m_animTex = 0;
    QTimer m_animTimer;
    int m_animFrame = 0;
    bool m_animPlaying = false;
    bool m_lastPlayable = false;
    QOpenGLVertexArrayObject m_vao;
    QOpenGLBuffer m_vbo{QOpenGLBuffer::VertexBuffer};

    std::unique_ptr<QOpenGLShaderProgram> m_tileProgram;
    std::unique_ptr<QOpenGLShaderProgram> m_filterProgram;
    std::unique_ptr<QOpenGLShaderProgram> m_waveletProgram;

    std::unique_ptr<QOpenGLFramebufferObject> m_baseFbo;
    std::unique_ptr<QOpenGLFramebufferObject> m_wavSrcFbo;
    std::unique_ptr<QOpenGLFramebufferObject> m_wavTmpFbo;
    std::unique_ptr<QOpenGLFramebufferObject> m_wavFbo[4]; // cur_1..cur_4
    std::unique_ptr<QOpenGLFramebufferObject> m_histFbo;   // 64x64 downsampled
};

#endif // GPU_PREVIEW_GL_WIDGET_H
