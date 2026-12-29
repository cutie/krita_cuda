/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef GPU_PREVIEW_GL_WIDGET_H
#define GPU_PREVIEW_GL_WIDGET_H

#include <QByteArray>
#include <QHash>
#include <QImage>
#include <QMatrix4x4>
#include <QOpenGLBuffer>
#include <QOpenGLExtraFunctions>
#include <QOpenGLFramebufferObject>
#include <QOpenGLShaderProgram>
#include <QOpenGLVertexArrayObject>
#include <QOpenGLWidget>
#include <QPointer>
#include <QRect>
#include <QRectF>
#include <QTimer>
#include <QVector>
#include <atomic>
#include <cstdint>
#include <memory>

#include <KoColorConversionTransformation.h>
#include <kis_canvas2.h>
#include <kis_image.h>
#include <kis_node.h>
#include <kis_paint_device.h>
#include <kis_signal_compressor.h>

class KoColorProfile;
class KisViewManager;

enum class GpuPreviewFilter {
    Normal = 0,
    LabL,
    HsvSInv,
    HsvS,
    HsvV,
    HsvH1,
    HsvH2,
    HsvH3,
    HsvHColor,
    TwoSplitAlt,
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
    DistanceLadder,
    DetailBands,
    DetailBandCoarse,
    DetailBandMid,
    DetailBandFine,
    SquintBase,
    SharpenWavelet6,
    LocalContrastSimple,
    SharpenMultiscale,
    SharpenOctave,
    SharpAbstract,
    CartoonSoft,
    CartoonHard,
    Cutout,
    VectorPainting,
    AdjustColors,
    BoostChroma,
    ChannelsRGB,
    Retinex,
    EqualizeHsv,
    PopShadows,
    Blur,
    FreakyDetails,
    MightyDetails,
    Deblur,
    Deform,
    TexturedGlass,
    Mosaic,
    Erode5,
    ErodeCirc3,
    DilateOct7,
    Dilate10,
    PdeFlow,
    Median25,
    Median20,
    Median10,
    Count
};

enum class GpuPreviewGridLayout {
    Single = 0, // 1x1 (uses m_filter)
    Cols2x1,    // 2 cols x 1 row (side-by-side)
    Cols1x2,    // 1 col  x 2 rows (stacked)
    Cols2x2,    // 2x2 (4 panes)
    Cols3x2,    // 3 cols x 2 rows (6 panes)
    Cols3x3,    // 3x3 (9 panes)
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

/**
 * Low-priority background worker running on a dedicated QThread.
 * Offloads all CPU/readback-heavy preview tasks (un-proofed soft-proofing
 * capture, animation frame compositing, and V/S/H histogram binning) off the
 * main canvas/GUI thread and yields immediately whenever drawing is active.
 */
class GpuPreviewWorker : public QObject
{
    Q_OBJECT
public:
    explicit GpuPreviewWorker(QObject *parent = nullptr);
    static GpuPreviewWorker *instance();

    // Register latest generation for a widget so superseded queued jobs abort in O(1)
    static void registerLatestGeneration(quintptr widgetId, quint64 generation);
    // Notify that a KisImage changed so the shared snapshot cache invalidates
    static void notifyImageModified(const void *imagePtr);

public Q_SLOTS:
    void captureSoftProof(quintptr widgetId,
                          quint64 generation,
                          KisImageWSP image,
                          QRectF viewRect,
                          QRect aligned,
                          bool mirrored,
                          int targetW,
                          int targetH,
                          const KoColorProfile *profile,
                          int intent,
                          int conversionFlags);

    void renderAnimFrame(quintptr widgetId,
                         quint64 generation,
                         KisImageWSP image,
                         int frame,
                         QRectF viewRect,
                         QRect aligned,
                         bool mirrored,
                         int targetW,
                         int targetH,
                         const KoColorProfile *profile,
                         int intent,
                         int conversionFlags);

    void computeHistogram(quintptr widgetId,
                          quint64 generation,
                          QByteArray rgbaPixels,
                          int pixelCount);

Q_SIGNALS:
    void softProofReady(quintptr widgetId,
                        quint64 generation,
                        QImage image,
                        QRectF viewRect,
                        QRect aligned,
                        bool mirrored);

    void animFrameReady(quintptr widgetId,
                        quint64 generation,
                        int frame,
                        QImage image,
                        QRectF viewRect,
                        QRect aligned,
                        bool mirrored);

    void jobDeferred(quintptr widgetId, quint64 generation);

    void histogramReady(quintptr widgetId,
                        quint64 generation,
                        GpuPreviewHistogramData data);
};

class GpuPreviewGLWidget : public QOpenGLWidget, protected QOpenGLExtraFunctions
{
    Q_OBJECT
public:
    explicit GpuPreviewGLWidget(QWidget *parent = nullptr, int slot = 1);
    ~GpuPreviewGLWidget() override;

    void setCanvas(KisCanvas2 *canvas);
    void setViewManager(KisViewManager *viewManager);

    void setFilter(GpuPreviewFilter filter);
    GpuPreviewFilter filter() const { return m_filter; }

    void setGridLayout(GpuPreviewGridLayout layout);
    GpuPreviewGridLayout gridLayout() const { return m_gridLayout; }
    static void gridDimensions(GpuPreviewGridLayout layout, int &cols, int &rows);

    void setPaneFilter(int index, GpuPreviewFilter filter);
    GpuPreviewFilter paneFilter(int index) const;
    static constexpr int MaxPanes = 9;

    void setWaveletBlurScale(float scale);
    float waveletBlurScale() const { return m_waveletBlurScale; }

    void setRespectCrop(bool respect);
    bool respectCrop() const { return m_respectCrop; }

    void setGreyscale(bool grey);
    bool greyscale() const { return m_greyscale; }

    void setAntiAliasing(bool enabled);
    bool antiAliasing() const { return m_antiAliasing; }

    void setFlipOverride(bool flip);
    bool flipOverride() const { return m_flipOverride; }
    void toggleFlipOverride();

    void setRotationDegrees(float deg);
    float rotationDegrees() const { return m_userRotationDeg; }
    void rotateByDegrees(float deltaDeg);

    void setUserZoom(float zoom);
    float userZoom() const { return m_userZoom; }
    void zoomByFactor(float factor, const QPointF &widgetLocalPos);
    void panBy(const QPointF &deltaLogicalPx);
    void resetView();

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
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void showEvent(QShowEvent *event) override;
    bool eventFilter(QObject *obj, QEvent *event) override;

private Q_SLOTS:
    void slotImageUpdated(const QRect &rc);
    void slotNodeChanged();
    void slotCanvasStateChanged();
    void slotTriggerUpdate();
    void slotBusyRetry();
    void slotAnimTick();
    void slotPollHistogramPbo();
    void slotStopHoverPan();
    void slotRefineTimeout();
    void slotSoftProofReady(quintptr widgetId,
                            quint64 generation,
                            QImage image,
                            QRectF viewRect,
                            QRect aligned,
                            bool mirrored);
    void slotAnimFrameReady(quintptr widgetId,
                            quint64 generation,
                            int frame,
                            QImage image,
                            QRectF viewRect,
                            QRect aligned,
                            bool mirrored);
    void slotWorkerJobDeferred(quintptr widgetId, quint64 generation);
    void slotHistogramReady(quintptr widgetId,
                            quint64 generation,
                            GpuPreviewHistogramData data);

private:
    bool isCanvasBusy() const;
    bool isPreviewInteracting() const;
    bool isCursorOverWidget() const;
    bool isTextInputFocused() const;
    bool matchesActionShortcut(const QKeyEvent *ke, const QString &actionName) const;
    bool matchesHoverPanKey(int key) const;
    void handleHoverPanMove(const QPointF &globalPos);
    void markDirtyAndSchedule(bool asyncSourceDirty);
    void triggerInteractiveRepaint();
    void dispatchSoftProofJob(const QRectF &viewRect, const QRect &aligned, bool mirrored, int fboW, int fboH);
    void dispatchAnimFrameJob(int frame, const QRectF &viewRect, const QRect &aligned, bool mirrored, int fboW, int fboH);
    void uploadAsyncImageToBaseFbo(const QImage &qimg, const QMatrix4x4 &mvp, const QRect &aligned,
                                   int fboW, int fboH);
    void blitCachedOutput(int vpW, int vpH);

    QString currentDocumentKey() const;
    QRectF computeViewImageRect(bool &outMirrored) const;
    QPointF cellCenterOffset(const QPointF &widgetLocalPos) const;
    QMatrix4x4 buildViewMvp(const QRectF &viewRect, bool mirrored,
                            double cellLogicalW, double cellLogicalH) const;
    float distanceScaleForFilter() const;
    static bool singleFilterNeedsWavelet(GpuPreviewFilter f);
    static bool isCompositeFilter(GpuPreviewFilter f);
    bool filterNeedsWavelet() const;
    bool animFrameRange(int &outStart, int &outEnd) const;
    void updatePlayableState();

    void ensureFbo(std::unique_ptr<QOpenGLFramebufferObject> &fbo, int w, int h,
                   GLenum internalFormat = GL_RGBA8);
    void buildShaders();
    void renderTilesToBaseFbo(const QRectF &viewRect, const QMatrix4x4 &mvp, int fboW, int fboH);
    void runAntiAliasPass(std::unique_ptr<QOpenGLFramebufferObject> &targetFbo, int w, int h);
    void runWaveletPasses(int fboW, int fboH);
    void startAsyncHistogramReadback();
    void drawQuad(float x0, float y0, float x1, float y1,
                  float u0, float v0, float u1, float v1);
    void drawTransformedViewQuad(const QMatrix4x4 &mvp, const QRectF &viewRect);

    enum class DragMode {
        None = 0,
        LeftPending,
        Pan,
        Zoom,
        Rotate
    };

    int m_slot = 1;
    QPointer<KisCanvas2> m_canvas;
    QPointer<KisViewManager> m_viewManager;
    KisSignalCompressor m_updateCompressor;
    KisSignalCompressor m_viewChangeCompressor;
    QTimer m_busyDeferTimer;
    QTimer m_refineTimer;

    GpuPreviewFilter m_filter = GpuPreviewFilter::Normal;
    GpuPreviewGridLayout m_gridLayout = GpuPreviewGridLayout::Single;
    GpuPreviewFilter m_paneFilters[MaxPanes] = {
        GpuPreviewFilter::Normal,
        GpuPreviewFilter::LabL,
        GpuPreviewFilter::HsvSInv,
        GpuPreviewFilter::WaveletBase,
        GpuPreviewFilter::WaveletCoarse,
        GpuPreviewFilter::WaveletMid,
        GpuPreviewFilter::WaveletFine,
        GpuPreviewFilter::HsvHColor,
        GpuPreviewFilter::Posterize,
    };
    float m_waveletBlurScale = 1.0f;
    bool m_respectCrop = true;
    bool m_greyscale = false;
    bool m_antiAliasing = false;
    bool m_flipOverride = false;
    float m_userRotationDeg = 0.0f;
    float m_userZoom = 1.0f;
    QPointF m_userPan;

    // Interactive mouse drag state
    DragMode m_dragMode = DragMode::None;
    QPointF m_dragStartPos;
    QPointF m_dragLastPos;
    float m_dragZoomStart = 1.0f;
    QPointF m_dragZoomAnchor;
    bool m_spaceHeld = false;

    // HoverPan (D / Ctrl+D / Shift+D) state over this preview widget
    bool m_hoverPanning = false;
    bool m_hoverCtrlHeld = false;
    bool m_hoverShiftHeld = false;
    bool m_hoverZooming = false;
    QPointF m_hoverLastGlobal;
    qreal m_hoverZoomStartY = 0.0;
    float m_hoverZoomStartLevel = 1.0f;
    QPointF m_hoverZoomAnchor;
    QTimer m_hoverPanReleaseTimer;

    bool m_locked = false;
    bool m_histogramEnabled = false;
    QHash<QString, GpuPreviewLockState> m_lockedViews;

    bool m_glInitialized = false;
    bool m_contentDirty = true;
    bool m_baseDirty = true;
    bool m_waveletDirty = true;
    bool m_histogramDirty = true;
    bool m_asyncSourceDirty = true;
    quint64 m_sourceGen = 0;
    quint64 m_inFlightGen = 0;
    int m_inFlightTargetW = 0;
    int m_inFlightTargetH = 0;
    quint64 m_histGen = 0;

    // Cached geometry/state for m_baseFbo and m_wavFbo[0..3] so switching
    // filters, toggling greyscale, or editing multi-view panes skips tile
    // gathering, FXAA, and all 4 wavelet rungs (< 0.05 ms filter switch).
    int m_cachedBaseW = 0;
    int m_cachedBaseH = 0;
    bool m_cachedBaseAA = false;
    bool m_cachedBaseAsync = false;
    bool m_cachedMirror = false;
    QRectF m_cachedViewRect;
    float m_cachedZoom = 1.0f;
    float m_cachedRotationDeg = 0.0f;
    QPointF m_cachedPan;
    int m_cachedWavW = 0;
    int m_cachedWavH = 0;
    float m_cachedWavScale = 0.0f;

    // Off-thread rendered image (soft-proofing un-proofed capture or animation frame)
    QImage m_asyncImage;
    QRectF m_asyncViewRect;
    QRect m_asyncAligned;
    bool m_asyncMirrored = false;
    int m_asyncAnimFrame = -1;

    GLuint m_tileSampler = 0;
    GLuint m_asyncSampler = 0;
    GLuint m_animTex = 0;
    int m_animTexW = 0;
    int m_animTexH = 0;
    bool m_asyncTexDirty = true;
    GLuint m_histPbo = 0;
    GLsync m_histFence = nullptr;
    QTimer m_histPollTimer;

    QTimer m_animTimer;
    int m_animFrame = 0;
    bool m_animPlaying = false;
    bool m_lastPlayable = false;
    QOpenGLVertexArrayObject m_vao;
    QOpenGLBuffer m_vbo{QOpenGLBuffer::VertexBuffer};

    std::unique_ptr<QOpenGLShaderProgram> m_tileProgram;
    std::unique_ptr<QOpenGLShaderProgram> m_aaProgram;
    std::unique_ptr<QOpenGLShaderProgram> m_filterProgram;
    std::unique_ptr<QOpenGLShaderProgram> m_waveletProgram;

    std::unique_ptr<QOpenGLFramebufferObject> m_baseFbo;
    std::unique_ptr<QOpenGLFramebufferObject> m_aaFbo;
    std::unique_ptr<QOpenGLFramebufferObject> m_cachedOutputFbo;
    std::unique_ptr<QOpenGLFramebufferObject> m_wavSrcFbo;
    std::unique_ptr<QOpenGLFramebufferObject> m_wavTmpFbo;
    std::unique_ptr<QOpenGLFramebufferObject> m_wavFbo[4]; // cur_1..cur_4
    std::unique_ptr<QOpenGLFramebufferObject> m_histFbo;   // 64x64 downsampled
};

Q_DECLARE_METATYPE(GpuPreviewHistogramData)

#endif // GPU_PREVIEW_GL_WIDGET_H
