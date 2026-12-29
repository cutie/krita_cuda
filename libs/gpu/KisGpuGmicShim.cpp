/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *
 *  Direct CUDA fast-path dispatcher invoked from bundled 3rdparty_vendor/gmic/src/gmic.cpp
 *  inside gmic::run<float>(...). Cross-platform (Linux + Windows).
 *
 *  Ported favorite commands execute directly on CUDA; every other command
 *  (or any unsupported multi-layer/chained script) returns false so gmic.cpp
 *  executes it normally on CPU.
 */

#include "KisGpuGmicOps.h"
#include "kritagpu_export.h"

#include <KConfigGroup>
#include <KSharedConfig>

#include <QDebug>
#include <QElapsedTimer>
#include <QString>
#include <QStringList>
#include <cstdlib>
#include <cstring>

namespace {

// Exact ABI-compatible mirror of cimg_library::CImg<float> / CImgList<float>
struct GmicImageF32 {
    unsigned int width;
    unsigned int height;
    unsigned int depth;
    unsigned int spectrum;
    bool is_shared;
    float *data;
};

struct GmicListF32 {
    unsigned int width;
    unsigned int allocated_width;
    GmicImageF32 *data;
};

QStringList splitGmicTokens(const QString &line)
{
    QStringList tokens;
    QString cur;
    bool inQuotes = false;
    for (int i = 0; i < line.size(); ++i) {
        const QChar ch = line[i];
        if (ch == QLatin1Char('"')) {
            inQuotes = !inQuotes;
            cur.append(ch);
        } else if (!inQuotes && ch.isSpace()) {
            if (!cur.isEmpty()) {
                tokens.append(cur);
                cur.clear();
            }
        } else {
            cur.append(ch);
        }
    }
    if (!cur.isEmpty()) tokens.append(cur);
    return tokens;
}

bool parseSingleCudaCommand(const char *commandLine, QString &outCmd, QStringList &outRawParams)
{
    if (!commandLine || !*commandLine) return false;
    const QStringList tokens = splitGmicTokens(QString::fromUtf8(commandLine));
    if (tokens.isEmpty()) return false;

    int i = 0;
    while (i < tokens.size()) {
        const QString &tok = tokens[i];
        if (tok == QLatin1String("v") || tok == QLatin1String("-v")
            || tok == QLatin1String("verbose") || tok == QLatin1String("-verbose")) {
            i += 2;
            continue;
        }
        if (tok.contains(QLatin1Char('='))) {
            ++i;
            continue;
        }
        if (tok == QLatin1String("skip") || tok == QLatin1String("-skip")) {
            i += 2;
            continue;
        }
        break;
    }
    if (i >= tokens.size()) return false;

    QString cmd = tokens[i++];
    if (cmd.startsWith(QLatin1Char('-'))) {
        cmd.remove(0, 1);
    }
    if (cmd.endsWith(QLatin1String("_preview")) && !KisGpuGmicOps::isCommandSupported(cmd)) {
        cmd.chop(8);
    }
    // Only intercept commands inside stock G'MIC-Qt that are verified 1:1 exact
    // ports of the upstream .gmic script. Unverified filters run on bundled CPU
    // gmic.cpp so stock G'MIC-Qt output is always indistinguishable from upstream.
    auto isVerifiedExactPort = [](const QString &c) -> bool {
        return c == QLatin1String("fx_zonesystem");
    };
    if (!isVerifiedExactPort(cmd)) {
        return false;
    }

    QString argStr;
    if (i < tokens.size()) {
        argStr = tokens[i++];
    }
    while (i < tokens.size()) {
        const QString &t = tokens[i];
        if (t == QLatin1String("v") || t == QLatin1String("-v")) {
            i += 2;
            continue;
        }
        return false;
    }

    outCmd = cmd;
    outRawParams.clear();
    if (!argStr.isEmpty()) {
        QString cur;
        bool inQuotes = false;
        for (int k = 0; k < argStr.size(); ++k) {
            const QChar ch = argStr[k];
            if (ch == QLatin1Char('"')) {
                inQuotes = !inQuotes;
            } else if (ch == QLatin1Char(',') && !inQuotes) {
                outRawParams.append(cur.trimmed());
                cur.clear();
            } else {
                cur.append(ch);
            }
        }
        outRawParams.append(cur.trimmed());
    }
    return true;
}

bool isShimDisabled()
{
    if (const char *env = std::getenv("KRITA_GMIC_CUDA_DISABLE")) {
        return std::strcmp(env, "0") != 0;
    }
    const KConfigGroup grp = KSharedConfig::openConfig()->group(QStringLiteral("GmicCuda"));
    return !grp.readEntry(QStringLiteral("EnableCudaAcceleration"), true);
}

bool isShimLogEnabled()
{
    if (const char *env = std::getenv("KRITA_GMIC_CUDA_LOG")) {
        return std::strcmp(env, "0") != 0;
    }
    const KConfigGroup grp = KSharedConfig::openConfig()->group(QStringLiteral("GmicCuda"));
    return grp.readEntry(QStringLiteral("LogDispatch"), false);
}

} // namespace

extern "C" KRITAGPU_EXPORT bool kritaGmicCudaTryRun(const char *command_line, void *imagesPtr)
{
    if (isShimDisabled() || !imagesPtr || !KisGpuGmicOps::isCudaAvailable()) {
        return false;
    }
    auto *list = static_cast<GmicListF32 *>(imagesPtr);
    if (list->width != 1 || !list->data) {
        return false;
    }
    GmicImageF32 &img = list->data[0];
    if (!img.data || img.width == 0 || img.height == 0 || img.depth != 1
        || (img.spectrum != 3 && img.spectrum != 4)) {
        return false;
    }

    QString cmd;
    QStringList rawParams;
    if (!parseSingleCudaCommand(command_line, cmd, rawParams)) {
        if (isShimLogEnabled()) {
            qInfo().noquote() << QStringLiteral("[G'MIC-CUDA] CPU fallback: %1")
                                     .arg(command_line ? QString::fromUtf8(command_line).left(120) : QStringLiteral("<null>"));
        }
        return false;
    }

    const QVector<float> params = KisGpuGmicOps::parseGmicParameters(cmd, rawParams);
    QElapsedTimer timer;
    if (isShimLogEnabled()) timer.start();

    if (KisGpuGmicOps::applyFilterToPlanarF32(img.data,
                                              int(img.width),
                                              int(img.height),
                                              int(img.spectrum),
                                              cmd,
                                              params,
                                              255.0f)) {
        if (isShimLogEnabled()) {
            qInfo().noquote()
                << QStringLiteral("[G'MIC-CUDA] GPU HIT %1 (%2x%3x%4) in %5 ms")
                       .arg(cmd)
                       .arg(img.width)
                       .arg(img.height)
                       .arg(img.spectrum)
                       .arg(double(timer.nsecsElapsed()) * 1e-6, 0, 'f', 2);
        }
        return true;
    }
    return false;
}
