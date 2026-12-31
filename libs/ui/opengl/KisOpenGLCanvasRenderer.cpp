/* This file is part of the KDE project
 * SPDX-FileCopyrightText: 2006-2013 Boudewijn Rempt <boud@valdyas.org>
 * SPDX-FileCopyrightText: 2015 Michael Abrahams <miabraha@gmail.com>
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#define GL_GLEXT_PROTOTYPES

#include "opengl/KisOpenGLCanvasRenderer.h"

#include "kis_algebra_2d.h"
#include "opengl/kis_opengl_shader_loader.h"
#include "canvas/kis_canvas2.h"
#include "canvas/kis_coordinates_converter.h"
#include "canvas/kis_display_filter.h"
#include "canvas/kis_canvas_widget_base.h"
#include "KisOpenGLModeProber.h"
#include "KisLevelCast.h"
#include "kis_canvas_resource_provider.h"
#include "kis_config.h"
#include "kis_debug.h"

#include <QPainter>
#include <QPainterPath>
#include <QOpenGLPaintDevice>
#include <QPointF>
#include <QTransform>
#include <QThread>
#include <QFile>
#include <QOpenGLShaderProgram>
#include <QOpenGLVertexArrayObject>
#include <QOpenGLBuffer>
#include <QOpenGLFramebufferObject>
#include <QOpenGLFramebufferObjectFormat>
#include <QOpenGLTexture>
#include <QMessageBox>
#include <QVector3D>
#include <KoCompositeOpRegistry.h>
#include <KoColorModelStandardIds.h>
#include "KisOpenGLBufferCircularStorage.h"
#include "kis_painting_tweaks.h"
#include <KisOptimizedBrushOutline.h>
#include <KisDisplayConfig.h>
#include "kis_image.h"
#include "kis_group_layer.h"
#include "kis_image_animation_interface.h"
#include "kis_image_config.h"
#include "kis_onion_skin_compositor.h"
#include "kis_paint_device.h"
#include "kis_paint_layer.h"
#include "kis_raster_keyframe_channel.h"
#include "KisSpriteLayer.h"

#include <atomic>
#ifdef HAVE_KRITA_CUDA_CANVAS
#include <KisGpuMergeHook.h>
#include <KisGpuStrokeSession.h>
#endif

#include <config-ocio.h>

#define NEAR_VAL -1000.0
#define FAR_VAL 1000.0

#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif

#define PROGRAM_VERTEX_ATTRIBUTE 0
#define PROGRAM_TEXCOORD_ATTRIBUTE 1

// These buffers are used only for painting checkers,
// so we can keep the number really low
static constexpr int NumberOfBuffers = 2;

struct KisOpenGLCanvasRenderer::Private
{
public:
    ~Private() {
        delete displayShader;
        delete checkerShader;
        delete solidColorShader;

        delete canvasBridge;
    }

    bool canvasInitialized{false};

    KisOpenGLImageTexturesSP openGLImageTextures;

    KisOpenGLShaderLoader shaderLoader;
    KisShaderProgram *displayShader{0};
    KisShaderProgram *checkerShader{0};
    KisShaderProgram *solidColorShader{0};
    QScopedPointer<QOpenGLShaderProgram> snapOutlineShader;
    int snapMvpLoc {-1};
    int snapTexLoc {-1};
    int snapInvVpLoc {-1};

    QScopedPointer<QOpenGLFramebufferObject> canvasFBO;

    bool displayShaderCompiledWithDisplayFilterSupport{false};

    GLfloat checkSizeScale;
    bool scrollCheckers;

    QSharedPointer<KisDisplayFilter> displayFilter;
    KisOpenGL::FilterMode filterMode;
    bool proofingConfigIsUpdated=false;

    bool wrapAroundMode{false};
    WrapAroundAxis wrapAroundModeAxis{WRAPAROUND_BOTH};

    // Stores a quad for drawing the canvas
    QOpenGLVertexArrayObject quadVAO;

    KisOpenGLBufferCircularStorage checkersVertexBuffer;
    KisOpenGLBufferCircularStorage checkersTextureVertexBuffer;

    QScopedPointer<QOpenGLTexture> refBgTexture;
    qint64 refBgCacheKey{0};

    QScopedPointer<QOpenGLShaderProgram> onionSkinShader;
    int onionMvpLoc{-1};
    int onionTexLoc{-1};
    int onionTintColorLoc{-1};
    int onionTintFactorLoc{-1};
    int onionOpacityLoc{-1};

    struct OnionTexKey {
        const void *node{nullptr};
        int frameKey{-1};
        bool operator==(const OnionTexKey &o) const { return node == o.node && frameKey == o.frameKey; }
    };
    struct OnionTexEntry {
        OnionTexKey key;
        int devSeq{-1};
        QRect bounds;
        QSharedPointer<QOpenGLTexture> tex;
        quint64 lastUse{0};
    };
    QVector<OnionTexEntry> onionTexCache;
    quint64 onionUseCounter{0};
    struct OnionLayerState {
        int lastSeq{-1};
        int lastActiveFrameKey{-1};
        int lastSpriteRev{-1};
    };
    QHash<const void *, OnionLayerState> onionLayerStates;
    bool hadOnionSkinsLastFrame{false};

    // Stores data for drawing tool outlines
    QOpenGLVertexArrayObject outlineVAO;
    QOpenGLBuffer lineVertexBuffer;
    QVector<QVector3D> lineVerticesStagingBuffer = {};

    QVector3D vertices[6];
    QVector2D texCoords[6];

    qreal pixelGridDrawingThreshold;
    bool pixelGridEnabled;
    QColor gridColor;
    QColor cursorColor;
    int cursorOutlineMode {0};

    std::atomic<bool> lodSwitchInProgress{false};

    CanvasBridge *canvasBridge;
    QSizeF pixelAlignedWidgetSize;
    QSize viewportDevicePixelSize;

    int xToColWithWrapCompensation(int x, const QRect &imageRect) {
        int firstImageColumn = openGLImageTextures->xToCol(imageRect.left());
        int lastImageColumn = openGLImageTextures->xToCol(imageRect.right());

        int colsPerImage = lastImageColumn - firstImageColumn + 1;
        int numWraps = floor(qreal(x) / imageRect.width());
        int remainder = x - imageRect.width() * numWraps;

        return colsPerImage * numWraps + openGLImageTextures->xToCol(remainder);
    }

    int yToRowWithWrapCompensation(int y, const QRect &imageRect) {
        int firstImageRow = openGLImageTextures->yToRow(imageRect.top());
        int lastImageRow = openGLImageTextures->yToRow(imageRect.bottom());

        int rowsPerImage = lastImageRow - firstImageRow + 1;
        int numWraps = floor(qreal(y) / imageRect.height());
        int remainder = y - imageRect.height() * numWraps;

        return rowsPerImage * numWraps + openGLImageTextures->yToRow(remainder);
    }

};

KisOpenGLCanvasRenderer::KisOpenGLCanvasRenderer(CanvasBridge *canvasBridge,
                                                 KisImageWSP image,
                                                 const KisDisplayConfig &displayConfig,
                                                 QSharedPointer<KisDisplayFilter> displayFilter)
    : d(new Private())
{
    d->canvasBridge = canvasBridge;

    const KisDisplayConfig &config = displayConfig;

    d->openGLImageTextures =
            KisOpenGLImageTextures::createImageTextures(image,
                                                        config.profile,
                                                        config.intent,
                                                        config.conversionFlags);


    setDisplayFilterImpl(displayFilter, true);
}

KisOpenGLCanvasRenderer::~KisOpenGLCanvasRenderer()
{
    delete d;
}

KisCanvas2 *KisOpenGLCanvasRenderer::canvas() const
{
    return d->canvasBridge->canvas();
}

QOpenGLContext *KisOpenGLCanvasRenderer::context() const
{
    return d->canvasBridge->openglContext();
}

qreal KisOpenGLCanvasRenderer::devicePixelRatioF() const
{
    return d->canvasBridge->devicePixelRatioF();
}

KisCoordinatesConverter *KisOpenGLCanvasRenderer::coordinatesConverter() const
{
    return d->canvasBridge->coordinatesConverter();
}

QColor KisOpenGLCanvasRenderer::borderColor() const
{
    return d->canvasBridge->borderColor();
}

void KisOpenGLCanvasRenderer::setDisplayFilter(QSharedPointer<KisDisplayFilter> displayFilter)
{
    setDisplayFilterImpl(displayFilter, false);
}

void KisOpenGLCanvasRenderer::setDisplayFilterImpl(QSharedPointer<KisDisplayFilter> displayFilter, bool initializing)
{
    bool needsInternalColorManagement =
            !displayFilter || displayFilter->useInternalColorManagement();

    bool needsFullRefresh = d->openGLImageTextures->setInternalColorManagementActive(needsInternalColorManagement, initializing);

    d->displayFilter = displayFilter;

    if (!initializing && needsFullRefresh) {
        canvas()->startUpdateInPatches(canvas()->image()->bounds());
    }
    else if (!initializing)  {
        canvas()->updateCanvas();
    }
}

void KisOpenGLCanvasRenderer::notifyImageColorSpaceChanged(const KoColorSpace *cs)
{
    // FIXME: on color space change the data is refetched multiple
    //        times by different actors!

    if (d->openGLImageTextures->setImageColorSpace(cs)) {
        canvas()->startUpdateInPatches(canvas()->image()->bounds());
    }
}

void KisOpenGLCanvasRenderer::setWrapAroundViewingMode(bool value)
{
    d->wrapAroundMode = value;
}

bool KisOpenGLCanvasRenderer::wrapAroundViewingMode() const
{
    return d->wrapAroundMode;
}

void KisOpenGLCanvasRenderer::setWrapAroundViewingModeAxis(WrapAroundAxis value)
{
    d->wrapAroundModeAxis = value;
}

WrapAroundAxis KisOpenGLCanvasRenderer::wrapAroundViewingModeAxis() const
{
    return d->wrapAroundModeAxis;
}

void KisOpenGLCanvasRenderer::initializeGL()
{
    KisOpenGL::initializeContext(context());
    initializeOpenGLFunctions();

    KisConfig cfg(true);
    d->openGLImageTextures->setProofingConfig(canvas()->proofingConfiguration());
    d->openGLImageTextures->initGL(context()->functions());
    d->openGLImageTextures->generateCheckerTexture(KisCanvasWidgetBase::createCheckersImage(cfg.checkSize()));

    initializeShaders();

    // If we support OpenGL 3.0, then prepare our VAOs and VBOs for drawing
    if (KisOpenGL::supportsVAO()) {
        d->quadVAO.create();
        d->quadVAO.bind();

        glEnableVertexAttribArray(PROGRAM_VERTEX_ATTRIBUTE);
        glEnableVertexAttribArray(PROGRAM_TEXCOORD_ATTRIBUTE);

        d->checkersVertexBuffer.allocate(NumberOfBuffers, 6 * 3 * sizeof(float));
        d->checkersTextureVertexBuffer.allocate(NumberOfBuffers, 6 * 2 * sizeof(float));

        // Create the outline buffer, this buffer will store the outlines of
        // tools and will frequently change data
        d->outlineVAO.create();
        d->outlineVAO.bind();

        glEnableVertexAttribArray(PROGRAM_VERTEX_ATTRIBUTE);

        // The outline buffer has a StreamDraw usage pattern, because it changes constantly
        d->lineVertexBuffer.create();
        d->lineVertexBuffer.setUsagePattern(QOpenGLBuffer::StreamDraw);
        d->lineVertexBuffer.bind();
        glVertexAttribPointer(PROGRAM_VERTEX_ATTRIBUTE, 3, GL_FLOAT, GL_FALSE, 0, 0);
    }

    d->canvasInitialized = true;
}

/**
 * Loads all shaders and reports compilation problems
 */
void KisOpenGLCanvasRenderer::initializeShaders()
{
    KIS_SAFE_ASSERT_RECOVER_RETURN(!d->canvasInitialized);

    delete d->checkerShader;
    delete d->solidColorShader;
    d->checkerShader = 0;
    d->solidColorShader = 0;

    try {
        d->checkerShader = d->shaderLoader.loadCheckerShader();
        d->solidColorShader = d->shaderLoader.loadSolidColorShader();
    } catch (const ShaderLoaderException &e) {
        reportFailedShaderCompilation(e.what());
    }

    // Inline per-pixel luminance-snapping outline shader (strictly 1px black or white)
    {
        auto prog = new QOpenGLShaderProgram();
        const bool isGL3 = KisOpenGL::hasOpenGL3();
        const char *vsrc = isGL3
            ? "#version 330 core\n"
              "in vec3 a_vertexPosition;\n"
              "uniform mat4 u_modelViewProjection;\n"
              "void main() { gl_Position = u_modelViewProjection * vec4(a_vertexPosition, 1.0); }\n"
            : "#version 120\n"
              "attribute vec3 a_vertexPosition;\n"
              "uniform mat4 u_modelViewProjection;\n"
              "void main() { gl_Position = u_modelViewProjection * vec4(a_vertexPosition, 1.0); }\n";
        const char *fsrc = isGL3
            ? "#version 330 core\n"
              "uniform sampler2D u_canvasTex;\n"
              "uniform vec2 u_invViewport;\n"
              "out vec4 fragColor;\n"
              "void main() {\n"
              "    vec2 uv = clamp(gl_FragCoord.xy * u_invViewport, vec2(0.0), vec2(1.0));\n"
              "    vec3 c = texture(u_canvasTex, uv).rgb;\n"
              "    float luma = dot(c, vec3(0.2126, 0.7152, 0.0722));\n"
              "    float bw = (luma >= 0.5) ? 0.0 : 1.0;\n"
              "    fragColor = vec4(bw, bw, bw, 1.0);\n"
              "}\n"
            : "#version 120\n"
              "uniform sampler2D u_canvasTex;\n"
              "uniform vec2 u_invViewport;\n"
              "void main() {\n"
              "    vec2 uv = clamp(gl_FragCoord.xy * u_invViewport, vec2(0.0), vec2(1.0));\n"
              "    vec3 c = texture2D(u_canvasTex, uv).rgb;\n"
              "    float luma = dot(c, vec3(0.2126, 0.7152, 0.0722));\n"
              "    float bw = (luma >= 0.5) ? 0.0 : 1.0;\n"
              "    gl_FragColor = vec4(bw, bw, bw, 1.0);\n"
              "}\n";
        prog->bindAttributeLocation("a_vertexPosition", PROGRAM_VERTEX_ATTRIBUTE);
        if (prog->addShaderFromSourceCode(QOpenGLShader::Vertex, vsrc) &&
            prog->addShaderFromSourceCode(QOpenGLShader::Fragment, fsrc) &&
            prog->link()) {
            d->snapMvpLoc = prog->uniformLocation("u_modelViewProjection");
            d->snapTexLoc = prog->uniformLocation("u_canvasTex");
            d->snapInvVpLoc = prog->uniformLocation("u_invViewport");
            d->snapOutlineShader.reset(prog);
        } else {
            delete prog;
            d->snapOutlineShader.reset();
        }
    }

    // Inline GPU onion-skin shader (tint + opacity + premultiply on GPU)
    {
        auto prog = new QOpenGLShaderProgram();
        const bool isGL3 = KisOpenGL::hasOpenGL3();
        const char *vsrc = isGL3
            ? "#version 330 core\n"
              "in vec3 a_vertexPosition;\n"
              "in vec2 a_texturePosition;\n"
              "uniform mat4 u_modelViewProjection;\n"
              "out vec2 v_uv;\n"
              "void main() { v_uv = a_texturePosition; gl_Position = u_modelViewProjection * vec4(a_vertexPosition, 1.0); }\n"
            : "#version 120\n"
              "attribute vec3 a_vertexPosition;\n"
              "attribute vec2 a_texturePosition;\n"
              "uniform mat4 u_modelViewProjection;\n"
              "varying vec2 v_uv;\n"
              "void main() { v_uv = a_texturePosition; gl_Position = u_modelViewProjection * vec4(a_vertexPosition, 1.0); }\n";
        const char *fsrc = isGL3
            ? "#version 330 core\n"
              "uniform sampler2D u_tex;\n"
              "uniform vec3 u_tintColor;\n"
              "uniform float u_tintFactor;\n"
              "uniform float u_opacity;\n"
              "in vec2 v_uv;\n"
              "out vec4 fragColor;\n"
              "void main() {\n"
              "    vec4 c = texture(u_tex, v_uv);\n"
              "    vec3 rgb = mix(c.rgb, u_tintColor, u_tintFactor);\n"
              "    float a = c.a * u_opacity;\n"
              "    fragColor = vec4(rgb * a, a);\n"
              "}\n"
            : "#version 120\n"
              "uniform sampler2D u_tex;\n"
              "uniform vec3 u_tintColor;\n"
              "uniform float u_tintFactor;\n"
              "uniform float u_opacity;\n"
              "varying vec2 v_uv;\n"
              "void main() {\n"
              "    vec4 c = texture2D(u_tex, v_uv);\n"
              "    vec3 rgb = mix(c.rgb, u_tintColor, u_tintFactor);\n"
              "    float a = c.a * u_opacity;\n"
              "    gl_FragColor = vec4(rgb * a, a);\n"
              "}\n";
        prog->bindAttributeLocation("a_vertexPosition", PROGRAM_VERTEX_ATTRIBUTE);
        prog->bindAttributeLocation("a_texturePosition", PROGRAM_TEXCOORD_ATTRIBUTE);
        if (prog->addShaderFromSourceCode(QOpenGLShader::Vertex, vsrc) &&
            prog->addShaderFromSourceCode(QOpenGLShader::Fragment, fsrc) &&
            prog->link()) {
            d->onionMvpLoc = prog->uniformLocation("u_modelViewProjection");
            d->onionTexLoc = prog->uniformLocation("u_tex");
            d->onionTintColorLoc = prog->uniformLocation("u_tintColor");
            d->onionTintFactorLoc = prog->uniformLocation("u_tintFactor");
            d->onionOpacityLoc = prog->uniformLocation("u_opacity");
            d->onionSkinShader.reset(prog);
            KisOnionSkinCompositor::setGpuOverlayEnabled(true);
        } else {
            delete prog;
            d->onionSkinShader.reset();
        }
    }

    initializeDisplayShader();
}

void KisOpenGLCanvasRenderer::initializeDisplayShader()
{
    KIS_SAFE_ASSERT_RECOVER_RETURN(!d->canvasInitialized);

    bool useHiQualityFiltering = d->filterMode == KisOpenGL::HighQualityFiltering;

    delete d->displayShader;
    d->displayShader = 0;

    try {
        d->displayShader = d->shaderLoader.loadDisplayShader(d->displayFilter, useHiQualityFiltering);
        d->displayShaderCompiledWithDisplayFilterSupport = bool(d->displayFilter);
    } catch (const ShaderLoaderException &e) {
        reportFailedShaderCompilation(e.what());
    }
}

/**
 * Displays a message box telling the user that
 * shader compilation failed and turns off OpenGL.
 */
void KisOpenGLCanvasRenderer::reportFailedShaderCompilation(const QString &context)
{
    KisConfig cfg(false);

    qDebug() << "Shader Compilation Failure: " << context;
    // TODO: Should do something else when using QtQuick2
    QMessageBox::critical(qApp->activeWindow(), i18nc("@title:window", "Krita"),
                          i18n("Krita could not initialize the OpenGL canvas:\n\n%1\n\n Krita will disable OpenGL and close now.", context),
                          QMessageBox::Close);

    cfg.disableOpenGL();
    cfg.setCanvasState("OPENGL_FAILED");
}

void KisOpenGLCanvasRenderer::resizeGL(int width, int height)
{
    {
        // just a sanity check!
        //
        // This is how QOpenGLCanvas sets the FBO and the viewport size. If
        // devicePixelRatioF() is non-integral, the result is truncated.
        // *Correction*: The FBO size is actually rounded, but the glViewport call
        // uses integer truncation and that's what really matters.
        int viewportWidth = static_cast<int>(width * devicePixelRatioF());
        int viewportHeight = static_cast<int>(height * devicePixelRatioF());

        // We expect the size to be adjusted in the converter at the higher
        // level of hierarchy. It happens in KisCanvasControllerWidget, which
        // then explicitly resizes the canvas widget.
        KIS_SAFE_ASSERT_RECOVER_NOOP(QSize(viewportWidth, viewportHeight) == coordinatesConverter()->viewportDevicePixelSize());
    }

    d->viewportDevicePixelSize = coordinatesConverter()->viewportDevicePixelSize();
    d->pixelAlignedWidgetSize = coordinatesConverter()->getCanvasWidgetSize();

    if (KisOpenGL::useFBOForToolOutlineRendering()) {
        QOpenGLFramebufferObjectFormat format;
        format.setInternalTextureFormat(d->canvasBridge->internalTextureFormat());
        d->canvasFBO.reset(new QOpenGLFramebufferObject(d->viewportDevicePixelSize, format));
    }
}

void KisOpenGLCanvasRenderer::paintCanvasOnly(const QRect &canvasImageDirtyRect, const QRect &viewportUpdateRect)
{
    if (d->canvasFBO) {
        if (!canvasImageDirtyRect.isEmpty()) {
            d->canvasFBO->bind();
            renderCanvasGL(canvasImageDirtyRect);
            d->canvasFBO->release();
        }
        QRect blitRect;
        if (viewportUpdateRect.isEmpty()) {
            blitRect = QRect(QPoint(), d->viewportDevicePixelSize);
        } else {
            const QTransform scale = QTransform::fromScale(1.0, -1.0) * QTransform::fromTranslate(0, d->pixelAlignedWidgetSize.height()) * QTransform::fromScale(devicePixelRatioF(), devicePixelRatioF());
            blitRect = scale.mapRect(QRectF(viewportUpdateRect)).toAlignedRect();
        }
        QOpenGLFramebufferObject::blitFramebuffer(nullptr, blitRect, d->canvasFBO.data(), blitRect, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        QOpenGLFramebufferObject::bindDefault();
    } else {
        QRect fullUpdateRect = canvasImageDirtyRect | viewportUpdateRect;
        if (fullUpdateRect.isEmpty()) {
            fullUpdateRect = QRect(QPoint(), d->viewportDevicePixelSize);
        }
        renderCanvasGL(fullUpdateRect);
    }
}

void KisOpenGLCanvasRenderer::paintToolOutline(const KisOptimizedBrushOutline &path, const QRect &viewportUpdateRect, const int thickness)
{
    const bool useSnap = (d->cursorOutlineMode == 2) &&
                         d->snapOutlineShader &&
                         d->canvasFBO && d->canvasFBO->isValid() &&
                         d->viewportDevicePixelSize.width() > 0 &&
                         d->viewportDevicePixelSize.height() > 0;
    // If Snap mode was requested but FBO isn't available, fall back to Halo so it never vanishes.
    const bool useHalo = !useSnap && (d->cursorOutlineMode == 1 || d->cursorOutlineMode == 2);

    QOpenGLShaderProgram *activeShader = useSnap
        ? static_cast<QOpenGLShaderProgram *>(d->snapOutlineShader.data())
        : static_cast<QOpenGLShaderProgram *>(d->solidColorShader);
    if (!activeShader || !activeShader->bind()) {
        return;
    }

    const QSizeF &widgetSize = d->pixelAlignedWidgetSize;

    // setup the mvp transformation
    QMatrix4x4 projectionMatrix;
    projectionMatrix.setToIdentity();
    // FIXME: It may be better to have the projection in device pixel, but
    //       this requires introducing a new coordinate system.
    projectionMatrix.ortho(0, widgetSize.width(), widgetSize.height(), 0, NEAR_VAL, FAR_VAL);

    // Set view/projection matrices
    QMatrix4x4 modelMatrix(coordinatesConverter()->flakeToWidgetTransform());
    modelMatrix.optimize();
    modelMatrix = projectionMatrix * modelMatrix;
    const int mvpLoc = useSnap ? d->snapMvpLoc : d->solidColorShader->location(Uniform::ModelViewProjection);
    const int colorLoc = useSnap ? -1 : d->solidColorShader->location(Uniform::FragmentColor);
    activeShader->setUniformValue(mvpLoc, modelMatrix);

    const QVector4D mainColor(d->cursorColor.redF(), d->cursorColor.greenF(), d->cursorColor.blueF(), 1.0f);

    if (useSnap) {
        glDisable(GL_BLEND);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, d->canvasFBO->texture());
        d->snapOutlineShader->setUniformValue(d->snapTexLoc, 0);
        d->snapOutlineShader->setUniformValue(
            d->snapInvVpLoc,
            QVector2D(1.0f / float(d->viewportDevicePixelSize.width()),
                      1.0f / float(d->viewportDevicePixelSize.height())));
    } else if (useHalo) {
        glEnable(GL_BLEND);
        glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
        glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
    } else {
        glEnable(GL_BLEND);
        d->solidColorShader->setUniformValue(colorLoc, mainColor);
        glBlendFuncSeparate(GL_ONE, GL_SRC_COLOR, GL_ZERO, GL_ONE);
        glBlendEquationSeparate(GL_FUNC_SUBTRACT, GL_FUNC_ADD);
    }

    const float haloStep = 1.0f / float(qMax(1.0, devicePixelRatioF()));
    const float ndcDx = (widgetSize.width() > 0.0) ? (2.0f * haloStep / float(widgetSize.width())) : 0.0f;
    const float ndcDy = (widgetSize.height() > 0.0) ? (2.0f * haloStep / float(widgetSize.height())) : 0.0f;
    const QVector4D haloColor(0.0f, 0.0f, 0.0f, 0.92f);
    auto drawSubpath = [&](GLenum mode, GLsizei count) {
        if (!useHalo) {
            glDrawArrays(mode, 0, count);
            return;
        }
        d->solidColorShader->setUniformValue(colorLoc, haloColor);
        const float offsets[4][2] = {
            {-ndcDx, 0.0f},
            { ndcDx, 0.0f},
            {0.0f, -ndcDy},
            {0.0f,  ndcDy},
        };
        for (const auto &off : offsets) {
            QMatrix4x4 shifted = modelMatrix;
            shifted(0, 3) += off[0];
            shifted(1, 3) += off[1];
            d->solidColorShader->setUniformValue(mvpLoc, shifted);
            glDrawArrays(mode, 0, count);
        }
        d->solidColorShader->setUniformValue(mvpLoc, modelMatrix);
        d->solidColorShader->setUniformValue(colorLoc, mainColor);
        glDrawArrays(mode, 0, count);
    };


    if (!viewportUpdateRect.isEmpty()) {
        const QRect deviceUpdateRect = widgetToSurface(viewportUpdateRect).toAlignedRect();
        glScissor(deviceUpdateRect.x(), deviceUpdateRect.y(), deviceUpdateRect.width(), deviceUpdateRect.height());
        glEnable(GL_SCISSOR_TEST);
    }

    // Paint the tool outline
    if (KisOpenGL::supportsVAO()) {
        d->outlineVAO.bind();
        d->lineVertexBuffer.bind();
    }


    if (thickness > 1) {
        // Because glLineWidth is not supported on all versions of OpenGL (or rather,
        // is limited to 1, as returned by GL_ALIASED_LINE_WIDTH_RANGE),
        // we'll instead generate mitered-triangles.

        const qreal halfWidth = (thickness * 0.5) / devicePixelRatioF();
        const qreal miterLimit = (5 * thickness) / devicePixelRatioF();

        for (auto it = path.begin(); it != path.end(); ++it) {
            const QPolygonF& polygon = *it;

            if (KisAlgebra2D::maxDimension(polygon.boundingRect()) < 0.5 * thickness) {
                continue;
            }

            int triangleCount = 0;
            d->lineVerticesStagingBuffer.clear();
            d->lineVerticesStagingBuffer.reserve((polygon.count() - 1) * 6);
            const bool closed = polygon.isClosed();

            for( int i = 1; i < polygon.count(); i++) {
                bool adjustFirst = closed? true: i > 1;
                bool adjustSecond = closed? true: i + 1 < polygon.count();

                QPointF p1 = polygon.at(i - 1);
                QPointF p2 = polygon.at(i);
                QPointF normal = p2 - p1;
                normal = KisAlgebra2D::normalize(QPointF(-normal.y(), normal.x()));

                QPointF c1 = p1 - (normal * halfWidth);
                QPointF c2 = p1 + (normal * halfWidth);
                QPointF c3 = p2 - (normal * halfWidth);
                QPointF c4 = p2 + (normal * halfWidth);

                // Add miter
                if (adjustFirst) {
                    QPointF pPrev = i >= 2 ?
                        QPointF(polygon.at(i-2)) :
                        QPointF(polygon.at(qMax(polygon.count() - 2, 0)));

                    pPrev = p1 - pPrev;

                    QPointF miter =
                        KisAlgebra2D::normalize(normal +
                                                KisAlgebra2D::normalize(
                                                    QPointF(-pPrev.y(), pPrev.x())));

                    const qreal dot = KisAlgebra2D::dotProduct(miter, normal);

                    const qreal dotMulti = dot != 0? 1.0/dot: 0.0;

                    if (KisAlgebra2D::norm((miter * halfWidth) * dotMulti) < miterLimit) {
                        c1 = p1 + ((miter * -halfWidth) * dotMulti);
                        c2 = p1 + ((miter * halfWidth) * dotMulti);
                    }
                }

                if (adjustSecond) {
                    QPointF pNext = i + 1 < polygon.count()? QPointF(polygon.at(i+1))
                                                             : QPointF(polygon.at(qMin(polygon.count(), 1)));
                    pNext = pNext - p2;
                    QPointF miter =
                        KisAlgebra2D::normalize(
                            normal + KisAlgebra2D::normalize(QPointF(-pNext.y(), pNext.x())));
                    const qreal dot = KisAlgebra2D::dotProduct(miter, normal);
                    const qreal dotMulti = dot != 0? 1.0/dot: 0.0;

                    if (KisAlgebra2D::norm((miter * halfWidth) * dotMulti) < miterLimit) {
                        c3 = p2 + ((miter * -halfWidth) * dotMulti);
                        c4 = p2 + (miter * halfWidth) * dotMulti;
                    }
                }

                d->lineVerticesStagingBuffer.append(QVector3D(c1));
                d->lineVerticesStagingBuffer.append(QVector3D(c3));
                d->lineVerticesStagingBuffer.append(QVector3D(c2));
                d->lineVerticesStagingBuffer.append(QVector3D(c4));
                d->lineVerticesStagingBuffer.append(QVector3D(c2));
                d->lineVerticesStagingBuffer.append(QVector3D(c3));
                triangleCount += 2;
            }

            if (KisOpenGL::supportsVAO()) {
                d->lineVertexBuffer.bind();
                d->lineVertexBuffer.allocate(d->lineVerticesStagingBuffer.constData(), 3 * d->lineVerticesStagingBuffer.size() * sizeof(float));
            }
            else {
                activeShader->enableAttributeArray(PROGRAM_VERTEX_ATTRIBUTE);
                activeShader->setAttributeArray(PROGRAM_VERTEX_ATTRIBUTE, d->lineVerticesStagingBuffer.constData());
            }

            drawSubpath(GL_TRIANGLES, triangleCount * 3);
        }
    } else {
        // Convert every disjointed subpath to a polygon and draw that polygon
        for (auto it = path.begin(); it != path.end(); ++it) {
            const QPolygonF& polygon = *it;

            if (KisAlgebra2D::maxDimension(polygon.boundingRect()) < 0.5) {
                continue;
            }

            const int verticesCount = polygon.count();

            if (d->lineVerticesStagingBuffer.size() < verticesCount) {
                d->lineVerticesStagingBuffer.resize(verticesCount);
            }

            for (int vertIndex = 0; vertIndex < verticesCount; vertIndex++) {
                QPointF point = polygon.at(vertIndex);
                d->lineVerticesStagingBuffer[vertIndex].setX(point.x());
                d->lineVerticesStagingBuffer[vertIndex].setY(point.y());
            }
            if (KisOpenGL::supportsVAO()) {
                d->lineVertexBuffer.bind();
                d->lineVertexBuffer.allocate(d->lineVerticesStagingBuffer.constData(), 3 * verticesCount * sizeof(float));
            }
            else {
                activeShader->enableAttributeArray(PROGRAM_VERTEX_ATTRIBUTE);
                activeShader->setAttributeArray(PROGRAM_VERTEX_ATTRIBUTE, d->lineVerticesStagingBuffer.constData());
            }



            drawSubpath(GL_LINE_STRIP, verticesCount);
        }
    }

    if (KisOpenGL::supportsVAO()) {
        d->lineVertexBuffer.release();
        d->outlineVAO.release();
    }

    if (!viewportUpdateRect.isEmpty()) {
        glDisable(GL_SCISSOR_TEST);
    }

    if (useSnap) {
        glBindTexture(GL_TEXTURE_2D, 0);
    }

    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_ONE, GL_ZERO);
    glDisable(GL_BLEND);

    activeShader->release();
}

void KisOpenGLCanvasRenderer::setLodResetInProgress(bool value)
{
    d->lodSwitchInProgress.store(value, std::memory_order_release);
}

void KisOpenGLCanvasRenderer::drawBackground(const QRect &updateRect)
{
    Q_UNUSED(updateRect);

    // Draw the border (that is, clear the whole widget to the border color)
    QColor widgetBackgroundColor = borderColor();

    const KoColorSpace *finalColorSpace =
            KoColorSpaceRegistry::instance()->colorSpace(RGBAColorModelID.id(),
                                                         d->openGLImageTextures->updateInfoBuilder().destinationColorSpace()->colorDepthId().id(),
                                                         d->openGLImageTextures->monitorProfile());

    KoColor convertedBackgroundColor = KoColor(widgetBackgroundColor, KoColorSpaceRegistry::instance()->rgb8());
    convertedBackgroundColor.convertTo(finalColorSpace);

    QVector<float> channels = QVector<float>(4);
    convertedBackgroundColor.colorSpace()->normalisedChannelsValue(convertedBackgroundColor.data(), channels);


    // Data returned by KoRgbU8ColorSpace comes in the order: blue, green, red.
    glClearColor(channels[2], channels[1], channels[0], 1.0);
    glClear(GL_COLOR_BUFFER_BIT);
}

void KisOpenGLCanvasRenderer::drawCheckers(const QRect &updateRect)
{
    Q_UNUSED(updateRect);

    if (!d->checkerShader) {
        return;
    }

    KisCoordinatesConverter *converter = coordinatesConverter();
    QTransform textureTransform;
    QTransform modelTransform;
    QRectF textureRect;
    QRectF modelRect;

    const QSizeF &widgetSize = d->pixelAlignedWidgetSize;
    QRectF viewportRect;
    if (!d->wrapAroundMode) {
        viewportRect = converter->imageRectInViewportPixels();
    }
    else {
        const QRectF ir = converter->imageRectInViewportPixels();
        viewportRect = converter->widgetToViewport(QRectF(0, 0, widgetSize.width(), widgetSize.height()));
        if (d->wrapAroundModeAxis == WRAPAROUND_HORIZONTAL) {
            viewportRect.setTop(ir.top());
            viewportRect.setBottom(ir.bottom());
        }
        else if (d->wrapAroundModeAxis == WRAPAROUND_VERTICAL) {
            viewportRect.setLeft(ir.left());
            viewportRect.setRight(ir.right());
        }
    }

    // TODO: check if it works correctly
    if (!canvas()->renderingLimit().isEmpty()) {
        const QRect vrect = converter->imageToViewport(canvas()->renderingLimit()).toAlignedRect();
        viewportRect &= vrect;
    }

    converter->getOpenGLCheckersInfo(viewportRect,
                                     &textureTransform, &modelTransform, &textureRect, &modelRect, d->scrollCheckers);

    textureTransform *= QTransform::fromScale(d->checkSizeScale / KisOpenGLImageTextures::BACKGROUND_TEXTURE_SIZE,
                                              d->checkSizeScale / KisOpenGLImageTextures::BACKGROUND_TEXTURE_SIZE);

    if (!d->checkerShader->bind()) {
        qWarning() << "Could not bind checker shader";
        return;
    }

    QMatrix4x4 projectionMatrix;
    projectionMatrix.setToIdentity();
    // FIXME: It may be better to have the projection in device pixel, but
    //       this requires introducing a new coordinate system.
    projectionMatrix.ortho(0, widgetSize.width(), widgetSize.height(), 0, NEAR_VAL, FAR_VAL);

    // Set view/projection matrices
    QMatrix4x4 modelMatrix(modelTransform);
    modelMatrix.optimize();
    modelMatrix = projectionMatrix * modelMatrix;
    d->checkerShader->setUniformValue(d->checkerShader->location(Uniform::ModelViewProjection), modelMatrix);

    QMatrix4x4 textureMatrix(textureTransform);
    d->checkerShader->setUniformValue(d->checkerShader->location(Uniform::TextureMatrix), textureMatrix);

    //Setup the geometry for rendering
    if (KisOpenGL::supportsVAO()) {
        KisPaintingTweaks::rectToVertices(d->vertices, modelRect);
        QOpenGLBuffer *vertexBuf = d->checkersVertexBuffer.getNextBuffer();

        vertexBuf->bind();
        vertexBuf->write(0, d->vertices, 3 * 6 * sizeof(float));
        glVertexAttribPointer(PROGRAM_VERTEX_ATTRIBUTE, 3, GL_FLOAT, GL_FALSE, 0, 0);


        KisPaintingTweaks::rectToTexCoords(d->texCoords, textureRect);
        QOpenGLBuffer *vertexTextureBuf = d->checkersTextureVertexBuffer.getNextBuffer();

        vertexTextureBuf->bind();
        vertexTextureBuf->write(0, d->texCoords, 2 * 6 * sizeof(float));
        glVertexAttribPointer(PROGRAM_TEXCOORD_ATTRIBUTE, 2, GL_FLOAT, GL_FALSE, 0, 0);
    }
    else {
        KisPaintingTweaks::rectToVertices(d->vertices, modelRect);
        d->checkerShader->enableAttributeArray(PROGRAM_VERTEX_ATTRIBUTE);
        d->checkerShader->setAttributeArray(PROGRAM_VERTEX_ATTRIBUTE, d->vertices);

        KisPaintingTweaks::rectToTexCoords(d->texCoords, textureRect);
        d->checkerShader->enableAttributeArray(PROGRAM_TEXCOORD_ATTRIBUTE);
        d->checkerShader->setAttributeArray(PROGRAM_TEXCOORD_ATTRIBUTE, d->texCoords);
    }

    // render checkers
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, d->openGLImageTextures->checkerTexture());

    glDrawArrays(GL_TRIANGLES, 0, 6);

    glBindTexture(GL_TEXTURE_2D, 0);
    d->checkerShader->release();
    glBindBuffer(GL_ARRAY_BUFFER, 0);
}

void KisOpenGLCanvasRenderer::drawRefBg(const QRect &updateRect)
{
    Q_UNUSED(updateRect);
    if (!d->checkerShader || !canvas() || !canvas()->image()) {
        return;
    }
    KisLevelViewController *ctrl = KisLevelViewController::instance();
    if (!ctrl->isRefBgEnabled()) {
        return;
    }
    const QImage snap = ctrl->parentSnapshot(canvas()->image());
    if (snap.isNull()) {
        return;
    }

    if (!d->refBgTexture || d->refBgCacheKey != snap.cacheKey()) {
        QImage premul(snap.size(), QImage::Format_RGBA8888_Premultiplied);
        premul.fill(Qt::transparent);
        {
            QPainter p(&premul);
            p.setOpacity(0.30);
            p.drawImage(0, 0, snap);
        }
        d->refBgTexture.reset(new QOpenGLTexture(premul, QOpenGLTexture::DontGenerateMipMaps));
        d->refBgTexture->setMinificationFilter(QOpenGLTexture::Linear);
        d->refBgTexture->setMagnificationFilter(QOpenGLTexture::Linear);
        d->refBgTexture->setWrapMode(QOpenGLTexture::ClampToEdge);
        d->refBgCacheKey = snap.cacheKey();
    }

    if (!d->checkerShader->bind()) {
        return;
    }

    const QSizeF &widgetSize = d->pixelAlignedWidgetSize;
    QMatrix4x4 projectionMatrix;
    projectionMatrix.setToIdentity();
    projectionMatrix.ortho(0, widgetSize.width(), widgetSize.height(), 0, NEAR_VAL, FAR_VAL);

    QMatrix4x4 modelMatrix(coordinatesConverter()->imageToWidgetTransform());
    modelMatrix.optimize();
    modelMatrix = projectionMatrix * modelMatrix;
    d->checkerShader->setUniformValue(d->checkerShader->location(Uniform::ModelViewProjection), modelMatrix);

    QMatrix4x4 textureMatrix;
    textureMatrix.setToIdentity();
    d->checkerShader->setUniformValue(d->checkerShader->location(Uniform::TextureMatrix), textureMatrix);

    const QRectF modelRect(canvas()->image()->bounds());
    const QRectF textureRect(0.0, 0.0, 1.0, 1.0);

    if (KisOpenGL::supportsVAO()) {
        KisPaintingTweaks::rectToVertices(d->vertices, modelRect);
        QOpenGLBuffer *vertexBuf = d->checkersVertexBuffer.getNextBuffer();
        vertexBuf->bind();
        vertexBuf->write(0, d->vertices, 3 * 6 * sizeof(float));
        glVertexAttribPointer(PROGRAM_VERTEX_ATTRIBUTE, 3, GL_FLOAT, GL_FALSE, 0, 0);

        KisPaintingTweaks::rectToTexCoords(d->texCoords, textureRect);
        QOpenGLBuffer *vertexTextureBuf = d->checkersTextureVertexBuffer.getNextBuffer();
        vertexTextureBuf->bind();
        vertexTextureBuf->write(0, d->texCoords, 2 * 6 * sizeof(float));
        glVertexAttribPointer(PROGRAM_TEXCOORD_ATTRIBUTE, 2, GL_FLOAT, GL_FALSE, 0, 0);
    } else {
        KisPaintingTweaks::rectToVertices(d->vertices, modelRect);
        d->checkerShader->enableAttributeArray(PROGRAM_VERTEX_ATTRIBUTE);
        d->checkerShader->setAttributeArray(PROGRAM_VERTEX_ATTRIBUTE, d->vertices);

        KisPaintingTweaks::rectToTexCoords(d->texCoords, textureRect);
        d->checkerShader->enableAttributeArray(PROGRAM_TEXCOORD_ATTRIBUTE);
        d->checkerShader->setAttributeArray(PROGRAM_TEXCOORD_ATTRIBUTE, d->texCoords);
    }

    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

    glActiveTexture(GL_TEXTURE0);
    d->refBgTexture->bind();

    glDrawArrays(GL_TRIANGLES, 0, 6);

    d->refBgTexture->release();
    glBindTexture(GL_TEXTURE_2D, 0);
    d->checkerShader->release();
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glDisable(GL_BLEND);
}

void KisOpenGLCanvasRenderer::drawOnionSkins(const QRect &updateRect)
{
    Q_UNUSED(updateRect);
    if (!d->onionSkinShader || !canvas() || !canvas()->image()) {
        return;
    }
    KisImageSP img = canvas()->image();
    if (!img->animationInterface()) {
        return;
    }

    KisNodeSP scopeRoot = img->isolationRootNode() ? img->isolationRootNode() : KisNodeSP(img->rootLayer());
    if (!scopeRoot) {
        return;
    }

    struct OnionTarget {
        KisPaintLayer *layer{nullptr};
        int evalTime{0};
        QTransform parentXf;
    };

    QVector<OnionTarget> onionTargets;
    std::function<void(KisNode *, int, const QTransform &)> collect =
        [&](KisNode *n, int evalTime, const QTransform &parentXf) {
        if (!n || !n->visible(false)) return;
        if (n != scopeRoot.data() && KisLevelCast::isLevelsRoot(n)) return;
        if (KisPaintLayer *pl = qobject_cast<KisPaintLayer *>(n)) {
            // If this layer/Sub-Xsheet itself has onion skin enabled, draw IT.
            if (pl->onionSkinEnabled() && pl->decorationsVisible()) {
                onionTargets.append({pl, evalTime, parentXf});
                return;
            }
            // Otherwise, if it's a Sub-Xsheet whose own bulb is OFF, descend into its
            // drawingSet so a child Sub-Xsheet (e.g. `arm` inside `cocohead`) renders
            // ONLY its own onion skin at the root level!
            if (KisSpriteLayer *sp = qobject_cast<KisSpriteLayer *>(pl)) {
                if (KisNodeSP set = sp->drawingSet()) {
                    const int childTime = sp->drawingAt(evalTime);
                    if (childTime >= 0) {
                        const QRect localBounds = sp->amortizedProjectionBoundsAtTime(evalTime);
                        const QTransform childXf = sp->worldTransformAt(evalTime, localBounds) * parentXf;
                        collect(set.data(), childTime, childXf);
                    }
                }
            }
            return;
        }
        for (KisNodeSP c = n->firstChild(); c; c = c->nextSibling()) {
            collect(c.data(), evalTime, parentXf);
        }
    };
    const int rootTime = img->animationInterface()->currentUITime();
    collect(scopeRoot.data(), rootTime, QTransform());
    d->hadOnionSkinsLastFrame = !onionTargets.isEmpty();
    if (onionTargets.isEmpty()) {
        return;
    }

    KisOnionSkinCompositor *comp = KisOnionSkinCompositor::instance();
    KisImageConfig cfg(true);
    const int numSkins = cfg.numberOfOnionSkins();
    const float tintFactor = float(cfg.onionSkinTintFactor()) / 255.0f;
    const QColor bckColor = cfg.onionSkinTintColorBackward();
    const QColor fwdColor = cfg.onionSkinTintColorForward();
    const qreal mainScale = int(cfg.onionSkinState(0)) * cfg.onionSkinOpacity(0) / 255.0;
    const QSet<int> labelFilter = comp->colorLabelFilter();
    const bool wrapAround = comp->wrapAround();
    const bool stEnabled = comp->shiftTraceEnabled();
    const auto flipMode = comp->shiftTraceFlipMode();
    const bool liveOnion = comp->liveOnionGestureActive();
    const float liveStrength = liveOnion ? comp->liveOnionStrength() : 1.0f;
    const float liveBias = liveOnion ? comp->liveOnionBias() : 0.0f;
    const float pastMult = liveOnion ? (1.0f - liveBias) : 1.0f;
    const float futureMult = liveOnion ? (1.0f + liveBias) : 1.0f;

    auto nextKeyTime = [&](KisKeyframeChannel *ch, int t, int originTime, bool backwards, const QSet<int> *usedTimes) -> int {
        const int maxSteps = qMax(1, ch->keyframeCount());
        for (int step = 0; step < maxSteps; ++step) {
            if (!ch->keyframeAt(t)) return -1;
            int next = backwards ? ch->previousKeyframeTime(t) : ch->nextKeyframeTime(t);
            if (!ch->keyframeAt(next)) {
                if (!wrapAround) return -1;
                next = backwards ? ch->lastKeyframeTime() : ch->firstKeyframeTime();
            }
            if (next == originTime || !ch->keyframeAt(next)) return -1;
            t = next;
            if (usedTimes && usedTimes->contains(t)) continue;
            KisKeyframeSP kf = ch->keyframeAt(t);
            if (!kf) return -1;
            if (labelFilter.isEmpty() || labelFilter.contains(kf->colorLabel())) {
                return t;
            }
        }
        return -1;
    };

    auto getOrUpload = [&](const void *nodePtr, int frameKey, int devSeq, const QRect &knownBounds,
                           std::function<KisPaintDeviceSP()> getDev) -> Private::OnionTexEntry * {
        ++d->onionUseCounter;
        for (auto &e : d->onionTexCache) {
            if (e.key.node == nodePtr && e.key.frameKey == frameKey) {
                if (e.devSeq == devSeq && e.tex) {
                    e.lastUse = d->onionUseCounter;
                    return &e;
                }
                // Stale content: re-upload in place
                KisPaintDeviceSP dev = getDev();
                if (!dev) { e.tex.reset(); return nullptr; }
                QRect b = knownBounds.isEmpty() ? dev->exactBounds() : knownBounds;
                if (b.isEmpty()) { e.tex.reset(); e.bounds = QRect(); e.devSeq = devSeq; e.lastUse = d->onionUseCounter; return nullptr; }
                QImage imgRgba = dev->convertToQImage(nullptr, b.x(), b.y(), b.width(), b.height()).convertToFormat(QImage::Format_RGBA8888);
                auto tex = QSharedPointer<QOpenGLTexture>::create(imgRgba, QOpenGLTexture::DontGenerateMipMaps);
                tex->setMinificationFilter(QOpenGLTexture::Linear);
                tex->setMagnificationFilter(QOpenGLTexture::Linear);
                tex->setWrapMode(QOpenGLTexture::ClampToEdge);
                e.tex = tex;
                e.bounds = b;
                e.devSeq = devSeq;
                e.lastUse = d->onionUseCounter;
                return &e;
            }
        }
        // Cache miss: upload tight exactBounds() once
        KisPaintDeviceSP dev = getDev();
        if (!dev) return nullptr;
        QRect b = knownBounds.isEmpty() ? dev->exactBounds() : knownBounds;
        if (b.isEmpty()) return nullptr;
        QImage imgRgba = dev->convertToQImage(nullptr, b.x(), b.y(), b.width(), b.height()).convertToFormat(QImage::Format_RGBA8888);
        auto tex = QSharedPointer<QOpenGLTexture>::create(imgRgba, QOpenGLTexture::DontGenerateMipMaps);
        tex->setMinificationFilter(QOpenGLTexture::Linear);
        tex->setMagnificationFilter(QOpenGLTexture::Linear);
        tex->setWrapMode(QOpenGLTexture::ClampToEdge);

        Private::OnionTexEntry entry;
        entry.key = {nodePtr, frameKey};
        entry.devSeq = devSeq;
        entry.bounds = b;
        entry.tex = tex;
        entry.lastUse = d->onionUseCounter;
        if (d->onionTexCache.size() >= 64) {
            int lruIdx = 0;
            for (int i = 1; i < d->onionTexCache.size(); ++i) {
                if (d->onionTexCache[i].lastUse < d->onionTexCache[lruIdx].lastUse) {
                    lruIdx = i;
                }
            }
            d->onionTexCache[lruIdx] = entry;
            return &d->onionTexCache[lruIdx];
        }
        d->onionTexCache.append(entry);
        return &d->onionTexCache.last();
    };

    const QSizeF &widgetSize = d->pixelAlignedWidgetSize;
    QMatrix4x4 projectionMatrix;
    projectionMatrix.setToIdentity();
    projectionMatrix.ortho(0, widgetSize.width(), widgetSize.height(), 0, NEAR_VAL, FAR_VAL);
    const QTransform imgToWidget = coordinatesConverter()->imageToWidgetTransform();
    const QRectF textureRect(0.0, 0.0, 1.0, 1.0);

    if (!d->onionSkinShader->bind()) {
        return;
    }
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glActiveTexture(GL_TEXTURE0);
    d->onionSkinShader->setUniformValue(d->onionTexLoc, 0);

    auto drawGhost = [&](const QSharedPointer<QOpenGLTexture> &tex, const QRect &bounds,
                         const QColor &tint, float tf, float op, const QTransform &stXf) {
        if (!tex || bounds.isEmpty() || op <= 0.001f) return;
        const QTransform combined = stXf.isIdentity() ? imgToWidget : (stXf * imgToWidget);
        QMatrix4x4 modelMatrix(combined);
        modelMatrix.optimize();
        modelMatrix = projectionMatrix * modelMatrix;
        d->onionSkinShader->setUniformValue(d->onionMvpLoc, modelMatrix);
        d->onionSkinShader->setUniformValue(d->onionTintColorLoc, QVector3D(tint.redF(), tint.greenF(), tint.blueF()));
        d->onionSkinShader->setUniformValue(d->onionTintFactorLoc, tf);
        d->onionSkinShader->setUniformValue(d->onionOpacityLoc, op);

        const QRectF modelRect(bounds);
        if (KisOpenGL::supportsVAO()) {
            KisPaintingTweaks::rectToVertices(d->vertices, modelRect);
            QOpenGLBuffer *vertexBuf = d->checkersVertexBuffer.getNextBuffer();
            vertexBuf->bind();
            vertexBuf->write(0, d->vertices, 3 * 6 * sizeof(float));
            glVertexAttribPointer(PROGRAM_VERTEX_ATTRIBUTE, 3, GL_FLOAT, GL_FALSE, 0, 0);

            KisPaintingTweaks::rectToTexCoords(d->texCoords, textureRect);
            QOpenGLBuffer *vertexTextureBuf = d->checkersTextureVertexBuffer.getNextBuffer();
            vertexTextureBuf->bind();
            vertexTextureBuf->write(0, d->texCoords, 2 * 6 * sizeof(float));
            glVertexAttribPointer(PROGRAM_TEXCOORD_ATTRIBUTE, 2, GL_FLOAT, GL_FALSE, 0, 0);
        } else {
            KisPaintingTweaks::rectToVertices(d->vertices, modelRect);
            d->onionSkinShader->enableAttributeArray(PROGRAM_VERTEX_ATTRIBUTE);
            d->onionSkinShader->setAttributeArray(PROGRAM_VERTEX_ATTRIBUTE, d->vertices);

            KisPaintingTweaks::rectToTexCoords(d->texCoords, textureRect);
            d->onionSkinShader->enableAttributeArray(PROGRAM_TEXCOORD_ATTRIBUTE);
            d->onionSkinShader->setAttributeArray(PROGRAM_TEXCOORD_ATTRIBUTE, d->texCoords);
        }
        tex->bind();
        glDrawArrays(GL_TRIANGLES, 0, 6);
        tex->release();
    };

    for (const OnionTarget &tgt : onionTargets) {
        KisPaintLayer *pl = tgt.layer;
        const int targetTime = tgt.evalTime;
        const QTransform &parentXf = tgt.parentXf;
        KisSpriteLayer *sp = qobject_cast<KisSpriteLayer *>(pl);
        KisRasterKeyframeChannel *ch = dynamic_cast<KisRasterKeyframeChannel *>(
            pl->getKeyframeChannel(KisKeyframeChannel::Raster.id()));
        if (!ch || ch->keyframeCount() <= 1) continue;

        const float layerOp = float(pl->opacity()) / 255.0f;
        const int curActiveTime = ch->activeKeyframeTime(targetTime);
        int curLayerSeq = pl->paintDevice() ? pl->paintDevice()->sequenceNumber() : 0;
        int curSpriteRev = 0;
        if (sp) {
            if (KisNodeSP master = sp->masterPaintLayer()) {
                if (master->paintDevice()) {
                    curSpriteRev = master->paintDevice()->sequenceNumber();
                }
            } else if (KisNodeSP set = sp->drawingSet()) {
                if (set->paintDevice()) {
                    curSpriteRev = set->paintDevice()->sequenceNumber();
                }
            }
        }
        const int curActiveFrameKey = sp ? curActiveTime : [&]() {
            KisRasterKeyframeSP ckf = ch->keyframeAt<KisRasterKeyframe>(curActiveTime);
            return ckf ? ckf->frameID() : -1;
        }();
        // Per-frame invalidation: if the layer's sequenceNumber (or a Sub-Xsheet's
        // poseRevision when edited from root via masterPaintLayer) changed while on
        // curActiveFrameKey, mark ONLY that frame's cached ghost texture stale so
        // untouched ghost frames stay hot in VRAM!
        Private::OnionLayerState &lst = d->onionLayerStates[pl];
        const bool seqChanged = (lst.lastSeq != -1 && lst.lastSeq != curLayerSeq);
        const bool revChanged = (sp && lst.lastSpriteRev != -1 && lst.lastSpriteRev != curSpriteRev);
        if (seqChanged || revChanged) {
            const int dirtyFrameKey = (lst.lastActiveFrameKey >= 0) ? lst.lastActiveFrameKey : curActiveFrameKey;
            for (auto &e : d->onionTexCache) {
                if (e.key.node == pl && (dirtyFrameKey < 0 || e.key.frameKey == dirtyFrameKey)) {
                    e.devSeq = -1;
                }
            }
        }
        lst.lastSeq = curLayerSeq;
        lst.lastSpriteRev = curSpriteRev;
        lst.lastActiveFrameKey = curActiveFrameKey;

        auto resolveGhost = [&](int ghostTime) -> Private::OnionTexEntry * {
            if (ghostTime < 0) return nullptr;
            if (sp) {
                return getOrUpload(sp, ghostTime, 1, QRect(), [sp, ghostTime]() {
                    return sp->resolveDeviceAtTime(ghostTime);
                });
            }
            KisRasterKeyframeSP kf = ch->keyframeAt<KisRasterKeyframe>(ghostTime);
            if (!kf) return nullptr;
            const int fid = kf->frameID();
            return getOrUpload(pl, fid, 1, QRect(), [kf, pl]() {
                KisPaintDeviceSP tmp = new KisPaintDevice(pl->paintDevice()->colorSpace());
                kf->writeFrameToDevice(tmp);
                return tmp;
            });
        };

        const int originTime = ch->activeKeyframeTime(targetTime);
        int tBack = originTime;
        int tFwd = originTime;

        if (stEnabled && flipMode != KisOnionSkinCompositor::ShiftTraceFlipMode::None) {
            if (flipMode == KisOnionSkinCompositor::ShiftTraceFlipMode::PrevGhost) {
                tBack = nextKeyTime(ch, tBack, originTime, true, nullptr);
                if (Private::OnionTexEntry *e = resolveGhost(tBack)) {
                    const QTransform xf = comp->shiftTraceGhostTransform(0) * parentXf;
                    drawGhost(e->tex, e->bounds, bckColor, 0.0f, layerOp, xf);
                }
            } else {
                tFwd = nextKeyTime(ch, tFwd, originTime, false, nullptr);
                if (Private::OnionTexEntry *e = resolveGhost(tFwd)) {
                    const QTransform xf = comp->shiftTraceGhostTransform(1) * parentXf;
                    drawGhost(e->tex, e->bounds, fwdColor, 0.0f, layerOp, xf);
                }
            }
            continue;
        }

        // Draw furthest skins first so nearest ghosts sit on top.
        // Snapshot tex + bounds by value so subsequent onionTexCache.append() reallocations cannot dangle.
        struct GhostDraw { QSharedPointer<QOpenGLTexture> tex; QRect bounds; QColor tint; float tf; float op; QTransform xf; };
        QVector<GhostDraw> draws;
        QSet<int> usedTimes;
        usedTimes.insert(originTime);
        for (int offset = 1; offset <= numSkins; ++offset) {
            if (tBack >= 0) {
                tBack = nextKeyTime(ch, tBack, originTime, true, &usedTimes);
                if (tBack >= 0) {
                    usedTimes.insert(tBack);
                    const float op = qBound(0.0f, float(mainScale * int(cfg.onionSkinState(-offset)) * cfg.onionSkinOpacity(-offset) / 255.0) * layerOp * liveStrength * pastMult, 1.0f);
                    if (op > 0.001f) {
                        if (Private::OnionTexEntry *e = resolveGhost(tBack)) {
                            const QTransform xf = ((stEnabled && offset == 1) ? comp->shiftTraceGhostTransform(0) : QTransform()) * parentXf;
                            draws.append({e->tex, e->bounds, bckColor, tintFactor, op, xf});
                        }
                    }
                }
            }
            if (tFwd >= 0) {
                tFwd = nextKeyTime(ch, tFwd, originTime, false, &usedTimes);
                if (tFwd >= 0) {
                    usedTimes.insert(tFwd);
                    const float op = qBound(0.0f, float(mainScale * int(cfg.onionSkinState(offset)) * cfg.onionSkinOpacity(offset) / 255.0) * layerOp * liveStrength * futureMult, 1.0f);
                    if (op > 0.001f) {
                        if (Private::OnionTexEntry *e = resolveGhost(tFwd)) {
                            const QTransform xf = ((stEnabled && offset == 1) ? comp->shiftTraceGhostTransform(1) : QTransform()) * parentXf;
                            draws.append({e->tex, e->bounds, fwdColor, tintFactor, op, xf});
                        }
                    }
                }
            }
        }
        for (int i = draws.size() - 1; i >= 0; --i) {
            const auto &g = draws[i];
            drawGhost(g.tex, g.bounds, g.tint, g.tf, g.op, g.xf);
        }
    }

    glBindTexture(GL_TEXTURE_2D, 0);
    d->onionSkinShader->release();
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glDisable(GL_BLEND);
}

void KisOpenGLCanvasRenderer::drawGrid(const QRect &updateRect)
{
    if (!d->solidColorShader->bind()) {
        return;
    }

    const QSizeF &widgetSize = d->pixelAlignedWidgetSize;

    QMatrix4x4 projectionMatrix;
    projectionMatrix.setToIdentity();
    // FIXME: It may be better to have the projection in device pixel, but
    //       this requires introducing a new coordinate system.
    projectionMatrix.ortho(0, widgetSize.width(), widgetSize.height(), 0, NEAR_VAL, FAR_VAL);

    // Set view/projection matrices
    QMatrix4x4 modelMatrix(coordinatesConverter()->imageToWidgetTransform());
    modelMatrix.optimize();
    modelMatrix = projectionMatrix * modelMatrix;
    d->solidColorShader->setUniformValue(d->solidColorShader->location(Uniform::ModelViewProjection), modelMatrix);

    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);

    d->solidColorShader->setUniformValue(
                d->solidColorShader->location(Uniform::FragmentColor),
                QVector4D(d->gridColor.redF(), d->gridColor.greenF(), d->gridColor.blueF(), 0.5f));

    QRectF widgetRect(0,0, widgetSize.width(), widgetSize.height());
    QRectF widgetRectInImagePixels = coordinatesConverter()->documentToImage(coordinatesConverter()->widgetToDocument(widgetRect));
    QRect wr = widgetRectInImagePixels.toAlignedRect();

    if (!d->wrapAroundMode) {
        wr &= d->openGLImageTextures->storedImageBounds();
    }

    if (!updateRect.isEmpty()) {
        const QRect updateRectInImagePixels = coordinatesConverter()->widgetToImage(updateRect).toAlignedRect();
        wr &= updateRectInImagePixels;
    }

    QPoint topLeftCorner = wr.topLeft();
    QPoint bottomRightCorner = wr.bottomRight() + QPoint(1, 1);
    QVector<QVector3D> grid;

    for (int i = topLeftCorner.x(); i <= bottomRightCorner.x(); ++i) {
        grid.append(QVector3D(i, topLeftCorner.y(), 0));
        grid.append(QVector3D(i, bottomRightCorner.y(), 0));
    }
    for (int i = topLeftCorner.y(); i <= bottomRightCorner.y(); ++i) {
        grid.append(QVector3D(topLeftCorner.x(), i, 0));
        grid.append(QVector3D(bottomRightCorner.x(), i, 0));
    }

    if (KisOpenGL::supportsVAO()) {
        d->outlineVAO.bind();
        d->lineVertexBuffer.bind();
        d->lineVertexBuffer.allocate(grid.constData(), 3 * grid.size() * sizeof(float));
    }
    else {
        d->solidColorShader->enableAttributeArray(PROGRAM_VERTEX_ATTRIBUTE);
        d->solidColorShader->setAttributeArray(PROGRAM_VERTEX_ATTRIBUTE, grid.constData());
    }

    glDrawArrays(GL_LINES, 0, grid.size());

    if (KisOpenGL::supportsVAO()) {
        d->lineVertexBuffer.release();
        d->outlineVAO.release();
    }

    d->solidColorShader->release();
    glDisable(GL_BLEND);
}

void KisOpenGLCanvasRenderer::drawImage(const QRect &updateRect)
{
    if (!d->displayShader) {
        return;
    }

    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);

    KisCoordinatesConverter *converter = coordinatesConverter();

    d->displayShader->bind();

    const QSizeF &widgetSize = d->pixelAlignedWidgetSize;

    QMatrix4x4 textureMatrix;
    textureMatrix.setToIdentity();
    d->displayShader->setUniformValue(d->displayShader->location(Uniform::TextureMatrix), textureMatrix);

    QRectF widgetRect(0,0, widgetSize.width(), widgetSize.height());

    if (!updateRect.isEmpty()) {
        widgetRect &= updateRect;
    }

    QRectF widgetRectInImagePixels = converter->documentToImage(converter->widgetToDocument(widgetRect));

    const QRect renderingLimit = canvas()->renderingLimit();

    if (!renderingLimit.isEmpty()) {
        widgetRectInImagePixels &= renderingLimit;
    }

    qreal scaleX, scaleY;
    converter->imagePhysicalScale(&scaleX, &scaleY);

    d->displayShader->setUniformValue(d->displayShader->location(Uniform::ViewportScale), (GLfloat) scaleX);
    d->displayShader->setUniformValue(d->displayShader->location(Uniform::TexelSize), (GLfloat) d->openGLImageTextures->texelSize());

    QRect ir = d->openGLImageTextures->storedImageBounds();
    QRect wr = widgetRectInImagePixels.toAlignedRect();

    if (!d->wrapAroundMode) {
        // if we don't want to paint wrapping images, just limit the
        // processing area, and the code will handle all the rest
        wr &= ir;
    }
    else if (d->wrapAroundModeAxis == WRAPAROUND_HORIZONTAL) {
        wr.setTop(ir.top());
        wr.setBottom(ir.bottom());
    }
    else if (d->wrapAroundModeAxis == WRAPAROUND_VERTICAL) {
        wr.setLeft(ir.left());
        wr.setRight(ir.right());
    }

    const int firstColumn = d->xToColWithWrapCompensation(wr.left(), ir);
    const int lastColumn = d->xToColWithWrapCompensation(wr.right(), ir);
    const int firstRow = d->yToRowWithWrapCompensation(wr.top(), ir);
    const int lastRow = d->yToRowWithWrapCompensation(wr.bottom(), ir);

    const int minColumn = d->openGLImageTextures->xToCol(ir.left());
    const int maxColumn = d->openGLImageTextures->xToCol(ir.right());
    const int minRow = d->openGLImageTextures->yToRow(ir.top());
    const int maxRow = d->openGLImageTextures->yToRow(ir.bottom());

    const int imageColumns = maxColumn - minColumn + 1;
    const int imageRows = maxRow - minRow + 1;

    if (d->displayFilter) {
        d->displayFilter->setupTextures(this, d->displayShader);
    }

    const int firstCloneX = qFloor(qreal(firstColumn) / imageColumns);
    const int lastCloneX = qFloor(qreal(lastColumn) / imageColumns);
    const int firstCloneY = qFloor(qreal(firstRow) / imageRows);
    const int lastCloneY = qFloor(qreal(lastRow) / imageRows);

    for (int cloneY = firstCloneY; cloneY <= lastCloneY; cloneY++) {
        for (int cloneX = firstCloneX; cloneX <= lastCloneX; cloneX++) {

            const int localFirstCol = cloneX == firstCloneX ? KisAlgebra2D::wrapValue(firstColumn, imageColumns) : 0;
            const int localLastCol = cloneX == lastCloneX ? KisAlgebra2D::wrapValue(lastColumn, imageColumns) : imageColumns - 1;

            const int localFirstRow = cloneY == firstCloneY ? KisAlgebra2D::wrapValue(firstRow, imageRows) : 0;
            const int localLastRow = cloneY == lastCloneY ? KisAlgebra2D::wrapValue(lastRow, imageRows) : imageRows - 1;

            drawImageTiles(localFirstCol, localLastCol,
                           localFirstRow, localLastRow,
                           scaleX, scaleY, QPoint(cloneX, cloneY));
        }
    }

    d->displayShader->release();

    glDisable(GL_BLEND);
}

void KisOpenGLCanvasRenderer::drawImageTiles(int firstCol, int lastCol, int firstRow, int lastRow, qreal scaleX, qreal scaleY, const QPoint &wrapAroundOffset)
{
    KisCoordinatesConverter *converter = coordinatesConverter();
    const QSizeF &widgetSize = d->pixelAlignedWidgetSize;

    QMatrix4x4 projectionMatrix;
    projectionMatrix.setToIdentity();
    // FIXME: It may be better to have the projection in device pixel, but
    //       this requires introducing a new coordinate system.
    projectionMatrix.ortho(0, widgetSize.width(), widgetSize.height(), 0, NEAR_VAL, FAR_VAL);

    QTransform modelTransform = converter->imageToWidgetTransform();

    if (!wrapAroundOffset.isNull()) {
        const QRect ir = d->openGLImageTextures->storedImageBounds();

        const QTransform wrapAroundTranslate = QTransform::fromTranslate(ir.width() * wrapAroundOffset.x(),
                                                                   ir.height() * wrapAroundOffset.y());
        modelTransform = wrapAroundTranslate * modelTransform;
    }

    // Set view/projection matrices
    QMatrix4x4 modelMatrix(modelTransform);
    modelMatrix.optimize();
    modelMatrix = projectionMatrix * modelMatrix;
    d->displayShader->setUniformValue(d->displayShader->location(Uniform::ModelViewProjection), modelMatrix);

    int lastTileLodPlane = -1;

    for (int col = firstCol; col <= lastCol; col++) {
        for (int row = firstRow; row <= lastRow; row++) {

            KisTextureTile *tile =
                    d->openGLImageTextures->getTextureTileCR(col, row);

            if (!tile) {
                warnUI << "OpenGL: Trying to paint texture tile but it has not been created yet.";
                continue;
            }

            //Setup the geometry for rendering
            if (KisOpenGL::supportsVAO()) {
                const int tileIndex = d->openGLImageTextures->getTextureBufferIndexCR(col, row);

                const int vertexRectSize = 6 * 3 * sizeof(float);
                d->openGLImageTextures->tileVertexBuffer()->bind();
                glVertexAttribPointer(PROGRAM_VERTEX_ATTRIBUTE, 3, GL_FLOAT, GL_FALSE, 0, reinterpret_cast<void*>(tileIndex * vertexRectSize));

                const int textureRectSize = 6 * 2 * sizeof(float);
                d->openGLImageTextures->tileTexCoordBuffer()->bind();
                glVertexAttribPointer(PROGRAM_TEXCOORD_ATTRIBUTE, 2, GL_FLOAT, GL_FALSE, 0, reinterpret_cast<void*>(tileIndex * textureRectSize));

            } else {

                const QRectF textureRect = tile->tileRectInTexturePixels();
                const QRectF modelRect = tile->tileRectInImagePixels();

                KisPaintingTweaks::rectToVertices(d->vertices, modelRect);
                d->checkerShader->enableAttributeArray(PROGRAM_VERTEX_ATTRIBUTE);
                d->checkerShader->setAttributeArray(PROGRAM_VERTEX_ATTRIBUTE, d->vertices);

                KisPaintingTweaks::rectToTexCoords(d->texCoords, textureRect);
                d->checkerShader->enableAttributeArray(PROGRAM_TEXCOORD_ATTRIBUTE);
                d->checkerShader->setAttributeArray(PROGRAM_TEXCOORD_ATTRIBUTE, d->texCoords);
            }

            glActiveTexture(GL_TEXTURE0);

            // switching uniform is a rather expensive operation on macOS, so we change it only
            // when it is really needed
            const int currentLodPlane = tile->bindToActiveTexture(d->lodSwitchInProgress.load(std::memory_order_acquire));
            if (d->displayShader->location(Uniform::FixedLodLevel) >= 0 &&
                (lastTileLodPlane < 0 || lastTileLodPlane != currentLodPlane)) {

                d->displayShader->setUniformValue(d->displayShader->location(Uniform::FixedLodLevel),
                                                  (GLfloat) currentLodPlane);
                lastTileLodPlane = currentLodPlane;
            }

            if (currentLodPlane > 0) {
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST);
            } else if (SCALE_MORE_OR_EQUAL_TO(scaleX, scaleY, 2.0)) {
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            } else {
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

                switch(d->filterMode) {
                case KisOpenGL::NearestFilterMode:
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                    break;
                case KisOpenGL::BilinearFilterMode:
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                    break;
                case KisOpenGL::TrilinearFilterMode:
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
                    break;
                case KisOpenGL::HighQualityFiltering:
                    if (SCALE_LESS_THAN(scaleX, scaleY, 0.5)) {
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST);
                    } else {
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                    }
                    break;
                }
            }

            glDrawArrays(GL_TRIANGLES, 0, 6);
        }
    }

    glBindTexture(GL_TEXTURE_2D, 0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
}

void KisOpenGLCanvasRenderer::updateConfig()
{
    KisConfig cfg(true);
    d->checkSizeScale = KisOpenGLImageTextures::BACKGROUND_TEXTURE_CHECK_SIZE / static_cast<GLfloat>(cfg.checkSize());
    d->scrollCheckers = cfg.scrollCheckers();

    d->openGLImageTextures->generateCheckerTexture(KisCanvasWidgetBase::createCheckersImage(cfg.checkSize()));
    d->openGLImageTextures->updateConfig(cfg.useOpenGLTextureBuffer(), cfg.numMipmapLevels());
    d->filterMode = (KisOpenGL::FilterMode) cfg.openGLFilteringMode();

    updateCursorColor();
}

void KisOpenGLCanvasRenderer::updateCursorColor()
{
    KisConfig cfg(true);
    bool useSeparateEraserCursor = cfg.separateEraserCursor() &&
            canvas()->resourceManager()->resource(KoCanvasResource::CurrentEffectiveCompositeOp).toString() == COMPOSITE_ERASE;

    d->cursorColor = (!useSeparateEraserCursor) ? cfg.getCursorMainColor() : cfg.getEraserCursorMainColor();
    d->cursorOutlineMode = cfg.cursorOutlineMode();
}

void KisOpenGLCanvasRenderer::updatePixelGridMode()
{
    KisConfig cfg(true);

    d->pixelGridDrawingThreshold = cfg.getPixelGridDrawingThreshold();
    d->pixelGridEnabled = cfg.pixelGridEnabled();
    d->gridColor = cfg.getPixelGridColor();
}

QRectF KisOpenGLCanvasRenderer::widgetToSurface(const QRectF &rc)
{
    const qreal ratio = devicePixelRatioF();

    return QRectF(rc.x() * ratio,
                  (d->pixelAlignedWidgetSize.height() - rc.y() - rc.height()) * ratio,
                  rc.width() * ratio,
                  rc.height() * ratio);
}

QRectF KisOpenGLCanvasRenderer::surfaceToWidget(const QRectF &rc)
{
    const qreal ratio = devicePixelRatioF();

    return QRectF(rc.x() / ratio,
                  d->pixelAlignedWidgetSize.height() - (rc.y() + rc.height()) / ratio,
                  rc.width() / ratio,
                  rc.height() / ratio);
}


void KisOpenGLCanvasRenderer::renderCanvasGL(const QRect &updateRect)
{
    if ((d->displayFilter && d->displayFilter->updateShader()) ||
        (bool(d->displayFilter) != d->displayShaderCompiledWithDisplayFilterSupport)) {

        KIS_SAFE_ASSERT_RECOVER_NOOP(d->canvasInitialized);

        d->canvasInitialized = false; // TODO: check if actually needed?
        initializeDisplayShader();
        d->canvasInitialized = true;
    }

    if (KisOpenGL::supportsVAO()) {
        d->quadVAO.bind();
    }

    const bool useScissor = !updateRect.isEmpty() && !d->hadOnionSkinsLastFrame;
    QRect alignedUpdateRect = useScissor ? updateRect : QRect();
    if (useScissor) {
        const QRect deviceUpdateRect = widgetToSurface(updateRect).toAlignedRect();
        alignedUpdateRect = surfaceToWidget(deviceUpdateRect).toAlignedRect();

        glScissor(deviceUpdateRect.x(), deviceUpdateRect.y(), deviceUpdateRect.width(), deviceUpdateRect.height());
        glEnable(GL_SCISSOR_TEST);
    }

    drawBackground(alignedUpdateRect);
    drawCheckers(alignedUpdateRect);
    drawRefBg(alignedUpdateRect);
    drawImage(alignedUpdateRect);
    drawOnionSkins(alignedUpdateRect);

    if ((coordinatesConverter()->effectivePhysicalZoom() > d->pixelGridDrawingThreshold - 0.00001) && d->pixelGridEnabled) {
        drawGrid(alignedUpdateRect);
    }

    if (useScissor) {
        glDisable(GL_SCISSOR_TEST);
    }

    if (KisOpenGL::supportsVAO()) {
        d->quadVAO.release();
    }
}

void KisOpenGLCanvasRenderer::setDisplayConfig(const KisDisplayConfig &config)
{
    d->openGLImageTextures->setMonitorProfile(config.profile,
                                              config.intent,
                                              config.conversionFlags);
}

void KisOpenGLCanvasRenderer::channelSelectionChanged(const QBitArray &channelFlags)
{
    d->openGLImageTextures->setChannelFlags(channelFlags);
}


void KisOpenGLCanvasRenderer::finishResizingImage(qint32 w, qint32 h)
{
    if (d->canvasInitialized) {
        d->openGLImageTextures->slotImageSizeChanged(w, h);
    }
}

namespace {
class KisGpuCanvasUpdateInfo : public KisUpdateInfo
{
public:
    explicit KisGpuCanvasUpdateInfo(const QRect &rc)
        : m_dirtyRect(rc)
    {
    }
    QRect dirtyImageRect() const override { return m_dirtyRect; }
    int levelOfDetail() const override { return 0; }
private:
    QRect m_dirtyRect;
};
} // namespace

KisUpdateInfoSP KisOpenGLCanvasRenderer::startUpdateCanvasProjection(const QRect & rc)
{
    if (canvas()->proofingConfigUpdated()) {
        d->openGLImageTextures->setProofingConfig(canvas()->proofingConfiguration());
        canvas()->setProofingConfigUpdated(false);
    }
#ifdef HAVE_KRITA_CUDA_CANVAS
    const bool lodSwitching = d->lodSwitchInProgress.load(std::memory_order_acquire);
    if (!lodSwitching && d->openGLImageTextures->isGpuPresentActive()) {
        KisImageSP img = d->openGLImageTextures->image();
        if (img && KisGpuStrokeSession::validProjectionMirror(img, rc) != nullptr) {
            return new KisGpuCanvasUpdateInfo(rc);
        }
        // Soft proofing: the per-tile LCMS proofing transform on the CPU is
        // what made proofing slow; the presenter's LUT does it on the GPU.
        if (img && d->openGLImageTextures->softProofingActive()) {
            return new KisGpuCanvasUpdateInfo(rc);
        }
    }
    // Any CPU updateCache() fallback reads image->projection() directly:
    // ensure any VRAM-resident projection (e.g. from STACK_MERGE_GPU) is flushed
    // to CPU first so stale pixels never overwrite the canvas.
    if (KisImageSP img = d->openGLImageTextures->image()) {
        KisGpuMergeHook::flushImageBarrier(img.data(), /*invalidateGpu=*/false);
    }
#endif
    return d->openGLImageTextures->updateCache(rc, d->openGLImageTextures->image());
}


#ifdef HAVE_KRITA_CUDA_CANVAS
#include "KisGpuProfiler.h"
#endif

QRect KisOpenGLCanvasRenderer::updateCanvasProjection(KisUpdateInfoSP info)
{
#ifdef HAVE_KRITA_CUDA_CANVAS
    const bool prof = KisGpuProfiler::enabled();
    QElapsedTimer tUp;
    if (prof) tUp.start();
    if (const KisGpuCanvasUpdateInfo *gpuInfo = dynamic_cast<const KisGpuCanvasUpdateInfo *>(info.data())) {
        KisImageSP img = d->openGLImageTextures->image();
        const QRect rc = gpuInfo->dirtyImageRect();
        const KoColor defColor = (img && img->projection()) ? img->projection()->defaultPixel() : KoColor();
        const quint8 *defPx = (img && img->projection()) ? defColor.data() : nullptr;
        const bool needMips = (coordinatesConverter()->effectiveZoom() < 0.999);
        bool hadMirror = false;
        bool presented = false;
        if (img) {
            presented = KisGpuStrokeSession::withValidProjectionMirror(
                img, rc, [&](const KisGpuLayerMirror &mirror) {
                    hadMirror = true;
                    return d->openGLImageTextures->presentFromGpuProjection(mirror, rc, defPx, needMips);
                });
        }
        if (!presented) {
            // CPU projection fallback (soft-proofing, partial GPU/CPU batch, or invalid mirror):
            // flush any VRAM-resident tiles to image->projection() BEFORE reading CPU pixels!
            if (img) {
                KisGpuMergeHook::flushImageBarrier(img.data(), /*invalidateGpu=*/false);
            }
            presented = d->openGLImageTextures->presentFromCpuProjection(rc, needMips);
        }
        if (!presented) {
            if (prof) {
                KisGpuProfiler::log("CANVAS_UPDATE_FALLBACK reason=%s rect=%dx%d gpuActive=%d",
                                    !hadMirror ? "no_valid_mirror" : "present_failed",
                                    rc.width(), rc.height(),
                                    d->openGLImageTextures->isGpuPresentActive() ? 1 : 0);
            }
            if (img) {
                KisGpuMergeHook::flushImageBarrier(img.data(), /*invalidateGpu=*/false);
                KisOpenGLUpdateInfoSP fallback = d->openGLImageTextures->updateCache(rc, img);
                d->openGLImageTextures->recalculateCache(fallback, d->lodSwitchInProgress.load(std::memory_order_acquire));
            }
        }
        return kisGrowRect(coordinatesConverter()->imageToWidget(rc).toAlignedRect(), 2);
    }
#endif

    // See KisQPainterCanvas::updateCanvasProjection for more info
    bool isOpenGLUpdateInfo = dynamic_cast<KisOpenGLUpdateInfo*>(info.data());
    if (isOpenGLUpdateInfo) {
        const bool lodSwitching = d->lodSwitchInProgress.load(std::memory_order_acquire);
        d->openGLImageTextures->recalculateCache(info, lodSwitching);
#ifdef HAVE_KRITA_CUDA_CANVAS
        if (prof) {
            const QRect rc = info->dirtyImageRect();
            if (rc.width() >= 256 || rc.height() >= 256) {
                KisGpuProfiler::log("CANVAS_UPDATE_CPU rect=%dx%d ms=%.2fms lodSwitch=%d",
                                    rc.width(), rc.height(), tUp.nsecsElapsed() * 1e-6,
                                    lodSwitching ? 1 : 0);
            }
        }
#endif
    }

    const QRect dirty = kisGrowRect(coordinatesConverter()->imageToWidget(info->dirtyImageRect()).toAlignedRect(), 2);
    return dirty;
}

QVector<QRect> KisOpenGLCanvasRenderer::updateCanvasProjectionBatch(const QVector<KisUpdateInfoSP> &infoObjects)
{
    QVector<QRect> dirtyViewRects;
    dirtyViewRects.reserve(infoObjects.size());

    int i = 0;
    while (i < infoObjects.size()) {
#ifdef HAVE_KRITA_CUDA_CANVAS
        if (const auto *firstGpu = dynamic_cast<const KisGpuCanvasUpdateInfo *>(infoObjects[i].data())) {
            // Coalesce consecutive overlapping/nearby GPU update rects into a single zero-copy CUDA present pass!
            QRect merged = firstGpu->dirtyImageRect();
            qint64 sumArea = qint64(merged.width()) * qint64(merged.height());
            int j = i + 1;
            while (j < infoObjects.size()) {
                const auto *nextGpu = dynamic_cast<const KisGpuCanvasUpdateInfo *>(infoObjects[j].data());
                if (!nextGpu) break;
                const QRect candidate = merged | nextGpu->dirtyImageRect();
                const qint64 nextArea = sumArea + qint64(nextGpu->dirtyImageRect().width()) * qint64(nextGpu->dirtyImageRect().height());
                if (qint64(candidate.width()) * qint64(candidate.height()) <= nextArea * 2) {
                    merged = candidate;
                    sumArea = nextArea;
                    ++j;
                } else {
                    break;
                }
            }
            dirtyViewRects << updateCanvasProjection(new KisGpuCanvasUpdateInfo(merged));
            i = j;
            continue;
        }
#endif
        dirtyViewRects << updateCanvasProjection(infoObjects[i]);
        ++i;
    }
    return dirtyViewRects;
}

KisOpenGLImageTexturesSP KisOpenGLCanvasRenderer::openGLImageTextures() const
{
    return d->openGLImageTextures;
}
