/*
 *  SPDX-FileCopyrightText: 2010 Dmitry Kazakov <dimula73@gmail.com>
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "kis_abstract_compression.h"

KisAbstractCompression::KisAbstractCompression()
{
}

KisAbstractCompression::~KisAbstractCompression()
{
}

void KisAbstractCompression::adjustForDataSize(qint32 dataSize)
{
    Q_UNUSED(dataSize);
}

void KisAbstractCompression::linearizeColors(quint8 *input, quint8 *output,
                                             qint32 dataSize, qint32 pixelSize)
{
    quint8 *outputByte = output;
    quint8 *lastByte = input + dataSize -1;

    for(qint32 i = 0; i < pixelSize; i++) {
        quint8 *inputByte = input + i;
        while (inputByte <= lastByte) {
            *outputByte = *inputByte;
            outputByte++;
            inputByte+=pixelSize;
        }
    }
}

void KisAbstractCompression::delinearizeColors(quint8 *input, quint8 *output,
                                               qint32 dataSize, qint32 pixelSize)
{
    const qint32 strideSize = dataSize / pixelSize;

    // Fast specialized paths for common 4-bpp (RGBA8) and 8-bpp (RGBA16/F16) tiles
    if (pixelSize == 4) {
        const quint8 *p0 = input;
        const quint8 *p1 = input + strideSize;
        const quint8 *p2 = input + strideSize * 2;
        const quint8 *p3 = input + strideSize * 3;
        quint32 *dst = reinterpret_cast<quint32 *>(output);
        for (qint32 i = 0; i < strideSize; ++i) {
            dst[i] = static_cast<quint32>(p0[i])
                   | (static_cast<quint32>(p1[i]) << 8)
                   | (static_cast<quint32>(p2[i]) << 16)
                   | (static_cast<quint32>(p3[i]) << 24);
        }
        return;
    }

    if (pixelSize == 8) {
        const quint8 *p0 = input;
        const quint8 *p1 = input + strideSize;
        const quint8 *p2 = input + strideSize * 2;
        const quint8 *p3 = input + strideSize * 3;
        const quint8 *p4 = input + strideSize * 4;
        const quint8 *p5 = input + strideSize * 5;
        const quint8 *p6 = input + strideSize * 6;
        const quint8 *p7 = input + strideSize * 7;
        quint64 *dst = reinterpret_cast<quint64 *>(output);
        for (qint32 i = 0; i < strideSize; ++i) {
            dst[i] = static_cast<quint64>(p0[i])
                   | (static_cast<quint64>(p1[i]) << 8)
                   | (static_cast<quint64>(p2[i]) << 16)
                   | (static_cast<quint64>(p3[i]) << 24)
                   | (static_cast<quint64>(p4[i]) << 32)
                   | (static_cast<quint64>(p5[i]) << 40)
                   | (static_cast<quint64>(p6[i]) << 48)
                   | (static_cast<quint64>(p7[i]) << 56);
        }
        return;
    }

    quint8 *outputByte = output;
    quint8 *lastByte = output + dataSize - 1;
    quint8 *startByte = input;

    while (outputByte <= lastByte) {
        quint8 *inputByte = startByte;

        for (qint32 i = 0; i < pixelSize; i++) {
            *outputByte = *inputByte;
            outputByte++;
            inputByte += strideSize;
        }

        startByte++;
    }
}
