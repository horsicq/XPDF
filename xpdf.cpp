/* Copyright (c) 2022-2026 hors<horsicq@gmail.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */
#include "xpdf.h"
#include "xdecompress.h"
#include "xlzwdecoder.h"
#include <QBuffer>
#include <QFileDevice>
#include <QFileInfo>
#include <QPointer>
#include <QXmlStreamReader>
#include <QRegularExpression>
#include <QTimeZone>
#include <limits>
#include <functional>
#ifdef USE_PDFJSEMUL
#include "xjsemul.h"
#endif

namespace {
const qint64 PDF_DEFAULT_DECODE_OUTPUT_LIMIT = 100LL * 1024 * 1024;
const qint64 PDF_PALETTE_DECODE_OUTPUT_LIMIT = 1LL * 1024 * 1024;

qint64 pdfDecodeOutputLimit(qint64 nRequestedLimit)
{
    return (nRequestedLimit >= 0) ? qMin(nRequestedLimit, PDF_DEFAULT_DECODE_OUTPUT_LIMIT) : PDF_DEFAULT_DECODE_OUTPUT_LIMIT;
}

bool isPdfLineEnding(quint8 nChar)
{
    return (nChar == 10) || (nChar == 13);
}

bool isPdfStringTerminator(quint8 nChar)
{
    return (nChar == 0) || isPdfLineEnding(nChar);
}

bool isPdfTitleTerminator(quint8 nChar)
{
    return isPdfStringTerminator(nChar) || (nChar == '<');
}

bool isPdfStructuralDelimiter(quint8 nChar)
{
    return (nChar == '[') || (nChar == ']') || (nChar == '<') || (nChar == '>');
}

// PDF whitespace per ISO 32000 7.2.3: NUL, TAB, LF, FF, CR, SP.
bool isPdfWhitespaceByte(quint8 nChar)
{
    return (nChar == 0) || (nChar == 9) || (nChar == 10) || (nChar == 12) || (nChar == 13) || (nChar == ' ');
}

bool isPdfNameTerminator(quint8 nChar)
{
    return isPdfStringTerminator(nChar) || isPdfStructuralDelimiter(nChar) || (nChar == ' ') || (nChar == 9) || (nChar == 12) || (nChar == '(');
}

bool isPdfValueTerminator(quint8 nChar)
{
    return isPdfStringTerminator(nChar) || isPdfStructuralDelimiter(nChar) || (nChar == '/');
}

void skipBufferPdfSpace(const char *pData, qint32 nDataSize, qint32 *pnPos)
{
    while (*pnPos < nDataSize) {
        const quint8 nChar = static_cast<quint8>(pData[*pnPos]);
        if ((nChar == ' ') || (nChar == 9) || (nChar == 12)) {
            ++(*pnPos);
        } else {
            break;
        }
    }
}

void skipBufferPdfEnding(const char *pData, qint32 nDataSize, qint32 *pnPos)
{
    while (*pnPos < nDataSize) {
        const quint8 nChar = static_cast<quint8>(pData[*pnPos]);
        if (nChar == 10) {
            ++(*pnPos);
        } else if (nChar == 13) {
            ++(*pnPos);
            if ((*pnPos < nDataSize) && (static_cast<quint8>(pData[*pnPos]) == 10)) {
                ++(*pnPos);
            }
        } else {
            break;
        }
    }
}

XBinary::HANDLE_METHOD pdfFilterToHandleMethod(const QString &sFilter)
{
    XBinary::HANDLE_METHOD result = XBinary::HANDLE_METHOD_STORE;

    if (sFilter == QLatin1String("/FlateDecode")) {
        result = XBinary::HANDLE_METHOD_ZLIB;
    } else if (sFilter == QLatin1String("/LZWDecode")) {
        result = XBinary::HANDLE_METHOD_LZW_PDF;
    } else if (sFilter == QLatin1String("/ASCII85Decode")) {
        result = XBinary::HANDLE_METHOD_ASCII85;
    } else if (sFilter == QLatin1String("/ASCIIHexDecode")) {
        result = XBinary::HANDLE_METHOD_ASCIIHEX;
    } else if (sFilter == QLatin1String("/RunLengthDecode")) {
        result = XBinary::HANDLE_METHOD_RUNLENGTH;
    }

    return result;
}

bool isKnownStorePdfFilter(const QString &sFilter)
{
    // Filters we intentionally leave stored (image codecs / encryption) rather than an unhandled-filter miss.
    // ASCIIHexDecode and RunLengthDecode are NOT here: they now have real decoders (pdfFilterToHandleMethod).
    return sFilter.isEmpty() || (sFilter == QLatin1String("/DCTDecode")) || (sFilter == QLatin1String("/CCITTFaxDecode")) || (sFilter == QLatin1String("/JBIG2Decode")) ||
           (sFilter == QLatin1String("/JPXDecode")) || (sFilter == QLatin1String("/Crypt"));
}

XBinary::FPART makeFilePart(XBinary::FILEPART filePart, qint64 nFileOffset, qint64 nFileSize, const QString &sName)
{
    XBinary::FPART record = {};

    record.filePart = filePart;
    record.nFileOffset = nFileOffset;
    record.nFileSize = nFileSize;
    record.nVirtualAddress = XADDR_MAX;
    record.sName = sName;

    return record;
}

bool decompressPdfBuffer(const QByteArray &baData, XBinary::HANDLE_METHOD handleMethod, qint64 nProcessedLimit, QByteArray *pbaResult, XBinary::PDSTRUCT *pPdStruct, int earlyChange = -1)
{
    if (pbaResult) {
        pbaResult->clear();
    }

    if (!pbaResult || (handleMethod == XBinary::HANDLE_METHOD_STORE) || baData.isEmpty()) {
        return false;
    }

    XBinary::PDSTRUCT pdStructEmpty = XBinary::createPdStruct();
    if (!pPdStruct) {
        pPdStruct = &pdStructEmpty;
    }
    const XBinary::PDSTRUCTLIFETIME progressLifetime = XBinary::retainPdStructLifetime(pPdStruct);
    if (!progressLifetime.isValid()) return false;

    QBuffer sourceBuffer;
    sourceBuffer.setData(baData);

    QBuffer destBuffer;

    // ZLIB validates Adler32 by reading the completed output device.  Keep the
    // private staging buffer readable as well as writable so that strict
    // verification works for PDF FlateDecode stages.
    if (!sourceBuffer.open(QIODevice::ReadOnly) || !destBuffer.open(QIODevice::ReadWrite)) {
        sourceBuffer.close();
        destBuffer.close();
        return false;
    }

    XBinary::DATAPROCESS_STATE state = {};
    if (nProcessedLimit >= 0) {
        state.mapUnpackProperties.insert(XBinary::UNPACK_PROP_MAX_OUTPUT_SIZE, nProcessedLimit);
    }
    state.pDeviceInput = &sourceBuffer;
    state.pDeviceOutput = &destBuffer;
    state.nInputOffset = 0;
    state.nInputLimit = baData.size();
    state.nProcessedOffset = 0;
    state.nProcessedLimit = nProcessedLimit;
    state.bReadError = false;
    state.bWriteError = false;
    state.mapProperties.insert(XBinary::FPART_PROP_HANDLEMETHOD, static_cast<quint32>(handleMethod));

    XDecompress xDecompress;
    bool bResult = (handleMethod == XBinary::HANDLE_METHOD_LZW_PDF && earlyChange >= 0) ? XLZWDecoder::decompress_pdf_early(&state, pPdStruct, earlyChange) : xDecompress.decompress(&state, pPdStruct);
    const bool bProgressOwnerAlive = XBinary::isPdStructLifetimeAlive(progressLifetime);
    *pbaResult = destBuffer.data();

    sourceBuffer.close();
    destBuffer.close();

    if (!bProgressOwnerAlive) {
        pbaResult->clear();
        return false;
    }
    return bResult;
}

// Apply a filter chain (e.g. [/ASCII85Decode /FlateDecode]) in order. Stops at the first filter that has
// no decoder here (image codec / unknown), returning whatever was decoded so far. Returns true if any
// stage ran. This is what makes cascaded streams (a common obfuscation) decode instead of staying stored.
// nMaxOutput bounds EACH stage's inflated output so a decompression bomb (a tiny FlateDecode expanding to
// gigabytes, possibly compounded across a cascade and across many objects) cannot exhaust memory during triage.
bool decompressPdfChain(const QByteArray &baData, const QStringList &listFilters, QByteArray *pbaResult, XBinary::PDSTRUCT *pPdStruct,
                        qint64 nMaxOutput = 100 * 1024 * 1024)
{
    if (!pbaResult || (nMaxOutput < -1) || ((nMaxOutput >= 0) && (baData.size() > nMaxOutput))) return false;

    XBinary::PDSTRUCT pdStructEmpty = XBinary::createPdStruct();
    if (!pPdStruct) {
        pPdStruct = &pdStructEmpty;
    }
    const XBinary::PDSTRUCTLIFETIME progressLifetime = XBinary::retainPdStructLifetime(pPdStruct);
    if (!progressLifetime.isValid()) {
        pbaResult->clear();
        return false;
    }

    QByteArray baCurrent = baData;
    bool bAny = false;

    for (qint32 i = 0; i < listFilters.count(); ++i) {
        const XBinary::HANDLE_METHOD handleMethod = pdfFilterToHandleMethod(listFilters.at(i));
        if (handleMethod == XBinary::HANDLE_METHOD_STORE) {
            break;  // no decoder for this stage (DCT/CCITT/JBIG2/unknown) -> stop the chain
        }

        QByteArray baNext;
        if (decompressPdfBuffer(baCurrent, handleMethod, nMaxOutput, &baNext, pPdStruct)) {
            if (!XBinary::isPdStructLifetimeAlive(progressLifetime)) {
                pbaResult->clear();
                return false;
            }
            baCurrent = baNext;
            bAny = true;
        } else {
            if (!XBinary::isPdStructLifetimeAlive(progressLifetime)) {
                pbaResult->clear();
                return false;
            }
            // A supported stage that fails is not a partially successful
            // chain.  In particular, a quota rejection in a later filter
            // must not publish the preceding filter's intermediate bytes as
            // the extracted stream.
            pbaResult->clear();
            return false;
        }
    }

    *pbaResult = baCurrent;
    return bAny;
}

// Decode a single PDF literal "(...)" string starting at *pnPos (which must point at '('), honouring
// backslash escapes and balanced nested parentheses. Advances *pnPos past the closing ')'.
QString readPdfBufferLiteralString(const char *pData, qint32 nSize, qint32 *pnPos)
{
    QString sResult;
    qint32 i = *pnPos + 1;  // skip '('
    qint32 nDepth = 0;
    bool bBSlash = false;

    while (i < nSize) {
        const char c = pData[i];
        if (bBSlash) {
            switch (c) {
                case 'n': sResult.append(QChar('\n')); break;
                case 't': sResult.append(QChar('\t')); break;
                case 'r': sResult.append(QChar('\r')); break;
                case 'b': sResult.append(QChar('\b')); break;
                case 'f': sResult.append(QChar('\f')); break;
                default: sResult.append(QLatin1Char(c)); break;  // \( \) \\ and octal treated leniently
            }
            bBSlash = false;
            ++i;
            continue;
        }
        if (c == '\\') {
            bBSlash = true;
            ++i;
            continue;
        }
        if (c == '(') {
            ++nDepth;
            sResult.append(QLatin1Char(c));
            ++i;
            continue;
        }
        if (c == ')') {
            if (nDepth == 0) {
                ++i;
                break;
            }
            --nDepth;
            sResult.append(QLatin1Char(c));
            ++i;
            continue;
        }
        sResult.append(QLatin1Char(c));
        ++i;
    }

    *pnPos = i;
    return sResult;
}

// Scan a raw buffer (e.g. a decompressed object stream) for "/JS" keys with an inline literal or hex
// string value, returning the JavaScript source strings. Used to reach JS packed inside object streams.
QStringList extractJSStringsFromBuffer(const QByteArray &baData)
{
    QStringList listResult;

    const char *pData = baData.constData();
    const qint32 nSize = baData.size();
    qint32 nFrom = 0;

    while (nFrom < nSize) {
        const qint32 nIdx = baData.indexOf("/JS", nFrom);
        if (nIdx == -1) {
            break;
        }

        qint32 i = nIdx + 3;
        // Reject a longer name like "/JScript": /JS must be followed by a delimiter/whitespace/value.
        if ((i < nSize) && (QChar(QLatin1Char(pData[i])).isLetterOrNumber())) {
            nFrom = nIdx + 3;
            continue;
        }

        while ((i < nSize) && ((pData[i] == ' ') || (pData[i] == '\t') || (pData[i] == '\n') || (pData[i] == '\r') || (pData[i] == '\f') || (pData[i] == 0))) {
            ++i;
        }

        if ((i < nSize) && (pData[i] == '(')) {
            const QString sJs = readPdfBufferLiteralString(pData, nSize, &i);
            if (!sJs.trimmed().isEmpty() && !listResult.contains(sJs)) {
                listResult.append(sJs);
            }
            nFrom = i;
        } else if ((i + 1 < nSize) && (pData[i] == '<') && (pData[i + 1] != '<')) {
            const qint32 nEnd = baData.indexOf('>', i);
            if (nEnd != -1) {
                const QByteArray baHex = baData.mid(i + 1, nEnd - i - 1);
                const QString sJs = QString::fromLatin1(QByteArray::fromHex(baHex));
                if (!sJs.trimmed().isEmpty() && !listResult.contains(sJs)) {
                    listResult.append(sJs);
                }
                nFrom = nEnd + 1;
            } else {
                nFrom = nIdx + 3;
            }
        } else {
            nFrom = nIdx + 3;
        }
    }

    return listResult;
}

quint32 readUInt32BE(const QByteArray &baData, qint32 nOffset)
{
    return (static_cast<quint32>(static_cast<quint8>(baData.at(nOffset))) << 24) | (static_cast<quint32>(static_cast<quint8>(baData.at(nOffset + 1))) << 16) |
           (static_cast<quint32>(static_cast<quint8>(baData.at(nOffset + 2))) << 8) | static_cast<quint32>(static_cast<quint8>(baData.at(nOffset + 3)));
}

// Parse a PDF string value ("(...)" literal or "<hex>") EXACTLY into bytes, starting at nPos in baBuf.
// Unlike the streaming token reader this is null-safe and decodes octal \ddd and all backslash escapes --
// essential for binary values like the encryption /O /U and encrypted string content.
QByteArray parsePdfStringExact(const QByteArray &baBuf, qint32 nPos)
{
    QByteArray baResult;
    const qint32 nSize = baBuf.size();
    if ((nPos < 0) || (nPos >= nSize)) {
        return baResult;
    }

    const char cOpen = baBuf.at(nPos);

    if (cOpen == '<') {
        qint32 nEnd = baBuf.indexOf('>', nPos + 1);
        if (nEnd == -1) {
            nEnd = nSize;
        }
        QByteArray baHex = baBuf.mid(nPos + 1, nEnd - nPos - 1);
        baHex.replace(" ", "").replace("\t", "").replace("\r", "").replace("\n", "").replace("\f", "");
        return QByteArray::fromHex(baHex);
    }

    if (cOpen != '(') {
        return baResult;
    }

    qint32 i = nPos + 1;
    qint32 nDepth = 0;

    while (i < nSize) {
        const char c = baBuf.at(i);

        if (c == '\\') {
            ++i;
            if (i >= nSize) {
                break;
            }
            const char e = baBuf.at(i);
            if ((e >= '0') && (e <= '7')) {
                qint32 nVal = e - '0';
                ++i;
                for (qint32 k = 0; (k < 2) && (i < nSize) && (baBuf.at(i) >= '0') && (baBuf.at(i) <= '7'); ++k) {
                    nVal = (nVal * 8) + (baBuf.at(i) - '0');
                    ++i;
                }
                baResult.append(static_cast<char>(nVal & 0xFF));
                continue;
            }
            switch (e) {
                case 'n': baResult.append('\n'); break;
                case 'r': baResult.append('\r'); break;
                case 't': baResult.append('\t'); break;
                case 'b': baResult.append('\b'); break;
                case 'f': baResult.append('\f'); break;
                case '\n': break;  // line continuation
                case '\r':
                    if ((i + 1 < nSize) && (baBuf.at(i + 1) == '\n')) ++i;
                    break;
                default: baResult.append(e); break;  // \( \) \\ and any other
            }
            ++i;
            continue;
        }

        if (c == '(') {
            ++nDepth;
            baResult.append(c);
            ++i;
            continue;
        }
        if (c == ')') {
            if (nDepth == 0) {
                break;
            }
            --nDepth;
            baResult.append(c);
            ++i;
            continue;
        }

        baResult.append(c);
        ++i;
    }

    return baResult;
}

// Find "sKey" as a name token in baBuf (followed by whitespace or a value delimiter, so "/O" won't match
// inside "/OE") and return the exact bytes of its string value. Empty if not a "(...)"/"<hex>" value.
QByteArray rawStringValueInBuffer(const QByteArray &baBuf, const char *sKey)
{
    // Locate a name key ("/U") in the /Encrypt object bytes and return its literal/hex string value EXACTLY.
    // We deliberately do NOT try to tokenize/skip preceding string values: the /O//U values are raw binary that
    // frequently contains unescaped '(' ')' '\' bytes, and a "skip the string" walker desyncs on them (which
    // silently loses the following key). A textual indexOf is robust to that. The only residual hazard -- a
    // random preceding value that literally contains "/U(" -- is vanishingly unlikely and merely a false-negative.
    const qint32 nKeyLen = static_cast<qint32>(qstrlen(sKey));
    const qint32 nSize = baBuf.size();
    qint32 nFrom = 0;

    while (nFrom < nSize) {
        const qint32 nPos = baBuf.indexOf(sKey, nFrom);
        if (nPos == -1) {
            break;
        }

        qint32 i = nPos + nKeyLen;
        // Name boundary: the char after the key must not be an alnum (else it is a longer name like /UE vs /U).
        bool bBoundary = (i >= nSize);
        if (!bBoundary) {
            const char cNext = baBuf.at(i);
            bBoundary = !(((cNext >= 'A') && (cNext <= 'Z')) || ((cNext >= 'a') && (cNext <= 'z')) || ((cNext >= '0') && (cNext <= '9')));
        }

        if (bBoundary) {
            while ((i < nSize) && ((baBuf.at(i) == ' ') || (baBuf.at(i) == '\t') || (baBuf.at(i) == '\r') || (baBuf.at(i) == '\n') || (baBuf.at(i) == '\f'))) {
                ++i;
            }
            if ((i < nSize) && ((baBuf.at(i) == '(') || (baBuf.at(i) == '<'))) {
                return parsePdfStringExact(baBuf, i);
            }
        }

        nFrom = nPos + nKeyLen;
    }

    return QByteArray();
}

// Resolve the /CFM (crypt-filter method) of the crypt filter NAMED by sFilterName (e.g. the /StmF value "/StdCF"),
// scoped to that filter's sub-dictionary: find the filter name after "/CF", then the first "/CFM" that follows it.
// Returns e.g. "/AESV2" / "/AESV3" / "/V2", or empty if not found. This avoids the flattened-list "last /CFM wins"
// hazard when an /Encrypt dict defines multiple crypt filters with different methods.
QString cryptFilterMethodByName(QList<QString> *pListParts, const QString &sFilterName)
{
    if ((pListParts == nullptr) || sFilterName.isEmpty()) {
        return QString();
    }
    const qint32 nCount = pListParts->count();
    const qint32 nCFPos = pListParts->indexOf(QLatin1String("/CF"));
    qint32 nFilterPos = pListParts->indexOf(sFilterName, (nCFPos >= 0) ? nCFPos : 0);
    if (nFilterPos < 0) {
        nFilterPos = pListParts->indexOf(sFilterName);  // fallback: anywhere
    }
    if (nFilterPos < 0) {
        return QString();
    }
    for (qint32 i = nFilterPos + 1; i < nCount; ++i) {
        if (pListParts->at(i) == QLatin1String("/CFM")) {
            return ((i + 1) < nCount) ? pListParts->at(i + 1) : QString();
        }
    }
    return QString();
}

// Read a big-endian unsigned integer of nWidth bytes (0..8) at nOffset from a buffer. Width 0 -> default value per xref spec.
quint64 readBEValue(const quint8 *pData, qint64 nPos, qint32 nWidth)
{
    quint64 nResult = 0;

    for (qint32 i = 0; i < nWidth; ++i) {
        nResult = (nResult << 8) | pData[nPos + i];
    }

    return nResult;
}
}  // namespace

XPDF::XPDF(QIODevice *pDevice) : XBinary(pDevice)
{
    setReadFailureTracking(true);
    m_nDocumentInfoGeneration = getDeviceGeneration();
    m_bStructScanned = false;
    m_nHeaderOffset = -2;  // -2: not computed, -1: no header, >=0: header offset
    m_bDecryptChecked = false;
    m_bDecryptReady = false;
    m_bDecryptOwner = false;
}

qint64 XPDF::getHeaderOffset(PDSTRUCT *pPdStruct)
{
    if (m_nHeaderOffset != -2) {
        return m_nHeaderOffset;
    }

    qint64 nResult = -1;
    const qint64 nFileSize = getSize();

    if (nFileSize > 4) {
        if (read_uint32(0) == 0x46445025) {  // "%PDF" at offset 0 (fast path)
            nResult = 0;
        } else {
            // Adobe/ISO accept the "%PDF-" header anywhere in the first 1024 bytes (BOM, mail-mangling, embedding).
            const qint64 nScanSize = qMin<qint64>(nFileSize, 1024 + 5);
            nResult = find_signature(0, nScanSize, "'%PDF-'", nullptr, pPdStruct);
            if (nResult > 1024) {
                nResult = -1;
            }
        }
    }

    m_nHeaderOffset = nResult;

    return nResult;
}

bool XPDF::isValid(PDSTRUCT *pPdStruct)
{
    return getHeaderOffset(pPdStruct) != -1;
}

bool XPDF::isValid(QIODevice *pDevice, PDSTRUCT *pPdStruct)
{
    XPDF pdf(pDevice);
    return pdf.isValid(pPdStruct);
}

QString XPDF::getVersion()
{
    qint64 nHeader = getHeaderOffset(nullptr);
    if (nHeader < 0) {
        nHeader = 0;
    }

    return _readPDFString(nHeader + 5, 3, nullptr).sString;
}

XBinary::FT XPDF::getFileType()
{
    return FT_PDF;
}

XBinary::ENDIAN XPDF::getEndian()
{
    return ENDIAN_UNKNOWN;
}

qint64 XPDF::getFileFormatSize(PDSTRUCT *pPdStruct)
{
    return _calculateRawSize(pPdStruct);
}

QString XPDF::getFileFormatExt()
{
    return QStringLiteral("pdf");
}

QString XPDF::getFileFormatExtsString()
{
    return QStringLiteral("PDF (*.pdf)");
}

QString XPDF::getMIMEString()
{
    return QStringLiteral("application/pdf");
}

XBinary::MODE XPDF::getMode()
{
    return MODE_UNKNOWN;
}

QList<XPDF::OBJECT> XPDF::findObjects(qint64 nOffset, qint64 nSize, bool bDeepScan, PDSTRUCT *pPdStruct)
{
    qint64 nFileSize = getSize();
    if (nSize == -1) {
        nSize = nFileSize - nOffset;
    }

    QList<XPDF::OBJECT> listResult;

    qint64 nCurrentOffset = nOffset;
    qint64 nEndBound = nOffset + nSize;

    while (XBinary::isPdStructNotCanceled(pPdStruct) && (nCurrentOffset < nEndBound)) {
        const qint64 nIterEntry = nCurrentOffset;
        OS_STRING osString = _readPDFString(nCurrentOffset, 64, pPdStruct);

        if (_isObject(osString.sString)) {
            quint64 nID = getObjectID(osString.sString);
            qint64 nSearchStart = nCurrentOffset + osString.nSize;
            qint64 nSearchLen = qMax<qint64>(0, nEndBound - nSearchStart);
            qint64 nEndObjOffset = (nSearchLen > 0) ? find_ansiString(nSearchStart, nSearchLen, "endobj", pPdStruct) : -1;

            if (nEndObjOffset != -1) {
                OS_STRING osEndObj = _readPDFString(nEndObjOffset, 32, pPdStruct);

                if (_isEndObject(osEndObj.sString)) {
                    OBJECT objectRecord = {};
                    objectRecord.nOffset = nCurrentOffset;
                    objectRecord.nID = nID;
                    objectRecord.nGen = static_cast<quint32>(getObjectGen(osString.sString));
                    objectRecord.nSize = (nEndObjOffset + osEndObj.nSize) - nCurrentOffset;

                    listResult.append(objectRecord);

                    nCurrentOffset = nEndObjOffset + osEndObj.nSize;
                } else {
                    break;
                }
            } else {
                break;
            }
        } else if (_isComment(osString.sString)) {
            nCurrentOffset += osString.nSize;
        } else {
            bool bContinue = false;
            if (bDeepScan) {
                qint64 nRemain = nEndBound - nCurrentOffset;
                qint64 nObjKeyword = find_ansiString(nCurrentOffset, nRemain, " obj", pPdStruct);

                if (nObjKeyword != -1) {
                    nCurrentOffset = nObjKeyword;

                    while ((nCurrentOffset > 0) && XBinary::isPdStructNotCanceled(pPdStruct)) {
                        quint8 nPrevChar = read_uint8(nCurrentOffset - 1);

                        if (!(((nPrevChar >= '0') && (nPrevChar <= '9')) || (nPrevChar == ' '))) {
                            break;
                        }

                        --nCurrentOffset;
                    }

                    // Guarantee forward progress: if the walk-back lands on (or before) the offset we
                    // already tried this iteration, resume past the matched " obj" instead of spinning.
                    if (nCurrentOffset <= nIterEntry) {
                        nCurrentOffset = nObjKeyword + 4;
                    }

                    bContinue = (nCurrentOffset < nEndBound);
                }
            }

            if (!bContinue) {
                break;
            }
        }
    }

    return listResult;
}

qint32 XPDF::skipPDFString(qint64 *pnOffset, PDSTRUCT *pPdStruct)
{
    // 64 comfortably covers a full "NNNNNNNNNN GGGGG obj" header; the old 20-byte cap desynced on wide numbers.
    qint32 nSize = _readPDFString(*pnOffset, 64, pPdStruct).nSize;
    *pnOffset += nSize;
    return nSize;
}

qint32 XPDF::skipPDFEnding(qint64 *pnOffset, PDSTRUCT *pPdStruct)
{
    qint64 nStartOffset = *pnOffset;
    qint64 nFileSize = getSize();
    qint64 nCurrentOffset = *pnOffset;

    while ((nCurrentOffset < nFileSize) && XBinary::isPdStructNotCanceled(pPdStruct)) {
        quint8 nChar = read_uint8(nCurrentOffset);
        if (nChar == 10) {
            ++nCurrentOffset;
        } else if (nChar == 13) {
            ++nCurrentOffset;
            if ((nCurrentOffset < nFileSize) && (read_uint8(nCurrentOffset) == 10)) {
                ++nCurrentOffset;
            }
        } else {
            break;
        }
    }

    *pnOffset = nCurrentOffset;
    return static_cast<qint32>(nCurrentOffset - nStartOffset);
}

qint32 XPDF::skipPDFSpace(qint64 *pnOffset, PDSTRUCT *pPdStruct)
{
    qint64 nStartOffset = *pnOffset;
    qint64 nFileSize = getSize();
    qint64 nCurrentOffset = *pnOffset;

    while ((nCurrentOffset < nFileSize) && XBinary::isPdStructNotCanceled(pPdStruct)) {
        const quint8 nChar = read_uint8(nCurrentOffset);
        if ((nChar == ' ') || (nChar == 9) || (nChar == 12)) {
            ++nCurrentOffset;
        } else {
            break;
        }
    }

    *pnOffset = nCurrentOffset;
    return static_cast<qint32>(nCurrentOffset - nStartOffset);
}

QList<XPDF::OBJECT> XPDF::getObjectsFromStartxref(const STARTHREF *pStartxref, PDSTRUCT *pPdStruct)
{
    QList<XPDF::OBJECT> listResult;

    PDSTRUCT pdStructEmpty = XBinary::createPdStruct();
    if (!pPdStruct) {
        pPdStruct = &pdStructEmpty;
    }
    const PDSTRUCTLIFETIME progressLifetime = retainPdStructLifetime(pPdStruct);
    bool bProgressOwnerAlive = progressLifetime.isValid();
    if (!pStartxref || !bProgressOwnerAlive) return listResult;

    qint64 nTotalSize = getSize();

    qint64 nCurrentOffset = pStartxref->nXrefOffset;

    OS_STRING osStringHref = _readPDFString(nCurrentOffset, 20, pPdStruct);

    if (_isXref(osStringHref.sString)) {
        nCurrentOffset += osStringHref.nSize;

        QMap<qint64, quint64> mapObjects;

        while (bProgressOwnerAlive && XBinary::isPdStructNotCanceled(pPdStruct)) {
            OS_STRING osSection = _readPDFString(nCurrentOffset, 20, pPdStruct);

            if (!osSection.sString.isEmpty()) {
                quint64 nID = osSection.sString.section(" ", 0, 0).toULongLong();
                quint64 nNumberOfObjects = osSection.sString.section(" ", 1, 1).toULongLong();

                nCurrentOffset += osSection.nSize;

                if (nNumberOfObjects) {
                    qint32 _nFreeIndex = XBinary::getFreeIndex(pPdStruct);
                    XBinary::setPdStructInit(pPdStruct, _nFreeIndex, static_cast<qint32>(nNumberOfObjects));

                    for (quint64 i = 0; bProgressOwnerAlive && (i < nNumberOfObjects) && XBinary::isPdStructNotCanceled(pPdStruct); ++i) {
                        OS_STRING osObject = _readPDFString(nCurrentOffset, 20, pPdStruct);

                        // No forward progress means we hit EOF: a hostile subsection count (e.g. "0 99999999999")
                        // would otherwise spin for billions of no-op iterations.
                        if (osObject.nSize <= 0) {
                            break;
                        }

                        if (osObject.sString.section(" ", 2, 2) == "n") {
                            qint64 nObjectOffset = osObject.sString.section(" ", 0, 0).toULongLong();

                            if ((nObjectOffset > 0) && (nObjectOffset < nTotalSize)) {
                                mapObjects.insert(nObjectOffset, nID + i);
                            }
                        }

                        nCurrentOffset += osObject.nSize;
                        bProgressOwnerAlive = XBinary::setPdStructCurrentIncrementChecked(pPdStruct, _nFreeIndex, progressLifetime);
                        if (!bProgressOwnerAlive) return {};
                    }

                    if (bProgressOwnerAlive) {
                        XBinary::setPdStructFinished(pPdStruct, _nFreeIndex);
                    }
                } else {
                    break;
                }
            } else {
                break;
            }
        }

        QMapIterator<qint64, quint64> iterator(mapObjects);
        while (iterator.hasNext() && XBinary::isPdStructNotCanceled(pPdStruct)) {
            iterator.next();

            OBJECT object;
            object.nOffset = iterator.key();
            object.nID = iterator.value();
            object.nGen = 0;  // generation is re-parsed from the object header when needed (handleXpart)
            object.nSize = 0;

            listResult.append(object);
        }

        qint32 nNumberOfObjects = listResult.count();
        for (qint32 i = 0; (i < nNumberOfObjects - 1) && XBinary::isPdStructNotCanceled(pPdStruct); ++i) {
            listResult[i].nSize = listResult[i + 1].nOffset - listResult[i].nOffset;
        }

        if (!listResult.isEmpty()) {
            // The last (highest-offset) object ends at the xref table -- unless it physically lies past
            // the xref (linearized / early-xref layout), in which case bound it by the file size. Never negative.
            qint64 nEnd = pStartxref->nXrefOffset;
            if (nEnd <= listResult.last().nOffset) {
                nEnd = nTotalSize;
            }
            listResult.last().nSize = qMax<qint64>(0, nEnd - listResult.last().nOffset);
        }
    }

    return listResult;
}

void XPDF::refreshDeviceCaches()
{
    QFileDevice *file = qobject_cast<QFileDevice *>(getDevice());
    const QFileInfo info(file ? file->fileName() : QString());
    const qint64 size = file ? file->size() : -1;
    const QDateTime modified = info.lastModified();
    const QString name = file ? file->fileName() : QString();
    if (m_nDocumentInfoGeneration == getDeviceGeneration() && m_documentCacheFileSize == size &&
        m_documentCacheModified == modified && m_documentCacheFileName == name) return;
    m_nDocumentInfoGeneration = getDeviceGeneration();
    m_documentCacheFileSize = size; m_documentCacheModified = modified; m_documentCacheFileName = name;
    m_bXmpInfoScanned = false; m_xmpInfo.clear(); m_documentInfoPositive.clear(); m_documentInfoPrimaryAbsent.clear();
    m_bStructScanned = false; m_structureReadComplete = false; m_nHeaderOffset = -2;
    m_listStartHrefs.clear(); m_listObjectsCache.clear(); m_mapObjIdOffset.clear();
    m_mapLatestCompressed.clear(); m_mapLatestDirect.clear(); m_mapLatestDirectGeneration.clear();
    m_bDecryptChecked = false; m_bDecryptReady = false; m_bDecryptOwner = false;
    m_baDecryptPassword.clear(); m_baFileKey.clear(); m_security = XPDFCrypt::SECURITY();
    resetRTSNCache();
}

bool XPDF::cacheSafeStructure() const
{
    return m_bStructScanned && m_structureReadComplete && !m_listStartHrefs.isEmpty();
}

static bool pdfHasOnlyClassicXrefs(const QList<XPDF::STARTHREF> &entries)
{
    if (entries.isEmpty()) return false;
    for (const XPDF::STARTHREF &entry : entries)
        if (!entry.bIsXref) return false;
    return true;
}

void XPDF::scanStructure(PDSTRUCT *pPdStruct, qint64 nDecodeOutputLimit)
{
    refreshDeviceCaches();
    if (m_bStructScanned) {
        return;
    }
    m_mapLatestCompressed.clear();
    m_mapLatestDirect.clear(); m_mapLatestDirectGeneration.clear();

    PDSTRUCT pdStructEmpty = XBinary::createPdStruct();
    if (!pPdStruct) {
        pPdStruct = &pdStructEmpty;
    }
    const quint64 readFailures = getReadFailureGeneration();
    const PDSTRUCTLIFETIME progressLifetime = retainPdStructLifetime(pPdStruct);
    if (!progressLifetime.isValid()) return;
    getHeaderOffset(pPdStruct);  // ensure the header offset is resolved and cached
    if (!isPdStructLifetimeAlive(progressLifetime)) {
        m_listStartHrefs.clear();
        m_listObjectsCache.clear();
        m_mapObjIdOffset.clear();
        return;
    }

    m_listStartHrefs = findStartxrefs(0, pPdStruct);
    if (!isPdStructLifetimeAlive(progressLifetime)) {
        m_listStartHrefs.clear();
        m_listObjectsCache.clear();
        m_mapObjIdOffset.clear();
        return;
    }
    m_listObjectsCache.clear();
    m_mapObjIdOffset.clear();

    const qint32 nNumberOfHrefs = m_listStartHrefs.count();
    QSet<qint64> stSeenOffsets;

    if (nNumberOfHrefs) {
        for (qint32 i = 0; (i < nNumberOfHrefs) && XBinary::isPdStructNotCanceled(pPdStruct); ++i) {
            const STARTHREF &startxref = m_listStartHrefs.at(i);
            QList<OBJECT> listPart;

            if (startxref.bIsXref) {
                listPart = getObjectsFromStartxref(&startxref, pPdStruct);
            } else if (startxref.bIsObject) {
                bool bXrefStream = false;
                listPart = getObjectsFromXrefStream(startxref.nXrefOffset, &bXrefStream, pPdStruct, nDecodeOutputLimit);
                if (!isPdStructLifetimeAlive(progressLifetime)) {
                    m_listStartHrefs.clear();
                    m_listObjectsCache.clear();
                    m_mapObjIdOffset.clear();
                    return;
                }
                if (!bXrefStream) {
                    // Not a decodable cross-reference stream after all: fall back to the brute-force object scan.
                    listPart = findObjects(0, startxref.nFooterOffset, true, pPdStruct);
                }
            }
            if (!isPdStructLifetimeAlive(progressLifetime)) {
                m_listStartHrefs.clear();
                m_listObjectsCache.clear();
                m_mapObjIdOffset.clear();
                return;
            }

            const qint32 nCount = listPart.count();
            for (qint32 j = 0; j < nCount; ++j) {
                const OBJECT &o = listPart.at(j);
                if (!stSeenOffsets.contains(o.nOffset)) {
                    stSeenOffsets.insert(o.nOffset);
                    m_listObjectsCache.append(o);
                }
                // Later (newer) sections overwrite: the index resolves to the live revision, which is what
                // an indirect /Length lookup needs.
                m_mapObjIdOffset.insert(o.nID, o.nOffset);
            }
        }
    } else {
        m_listObjectsCache = findObjects(0, -1, false, pPdStruct);
        if (!isPdStructLifetimeAlive(progressLifetime)) {
            m_listStartHrefs.clear();
            m_listObjectsCache.clear();
            m_mapObjIdOffset.clear();
            return;
        }
        const qint32 nCount = m_listObjectsCache.count();
        for (qint32 j = 0; j < nCount; ++j) {
            m_mapObjIdOffset.insert(m_listObjectsCache.at(j).nID, m_listObjectsCache.at(j).nOffset);
        }
    }

    if (XBinary::isPdStructNotCanceled(pPdStruct)) {
        m_structureReadComplete = getReadFailureGeneration() == readFailures;
        m_bStructScanned = m_structureReadComplete;
        if (!m_structureReadComplete) m_nHeaderOffset = -2;
    } else {
        m_structureReadComplete = false;
        m_listStartHrefs.clear();
        m_listObjectsCache.clear();
        m_mapObjIdOffset.clear();
    }
}

QList<XPDF::OBJECT> XPDF::getObjectsFromXrefStream(qint64 nXrefOffset, bool *pbIsXrefStream, PDSTRUCT *pPdStruct, qint64 nDecodeOutputLimit)
{
    QList<OBJECT> listResult;

    if (pbIsXrefStream) {
        *pbIsXrefStream = false;
    }

    PDSTRUCT pdStructEmpty = XBinary::createPdStruct();
    if (!pPdStruct) {
        pPdStruct = &pdStructEmpty;
    }
    const PDSTRUCTLIFETIME progressLifetime = retainPdStructLifetime(pPdStruct);
    bool bProgressOwnerAlive = progressLifetime.isValid();
    if (!bProgressOwnerAlive) return listResult;

    const qint64 nFileSize = getSize();
    const qint64 nParserOutputLimit = pdfDecodeOutputLimit(nDecodeOutputLimit);
    QSet<qint64> stVisited;
    QSet<quint64> stSeenIds;
    qint64 nCurrentXref = nXrefOffset;
    m_mapLatestCompressed.clear();
    m_mapLatestDirect.clear(); m_mapLatestDirectGeneration.clear();

    while (bProgressOwnerAlive && (nCurrentXref >= 0) && (nCurrentXref < nFileSize) && (!stVisited.contains(nCurrentXref)) && XBinary::isPdStructNotCanceled(pPdStruct)) {
        stVisited.insert(nCurrentXref);

        OS_STRING osHead = _readPDFString(nCurrentXref, 40, pPdStruct);
        if (!_isObject(osHead.sString)) {
            break;
        }

        XPART xpart = handleXpart(nCurrentXref, 0, -1, pPdStruct, true, &m_mapObjIdOffset);
        bProgressOwnerAlive = isPdStructLifetimeAlive(progressLifetime);
        if (!bProgressOwnerAlive) return {};

        const QString sType = getFirstStringValueByKey(&(xpart.listParts), QLatin1String("/Type"), pPdStruct).var.toString();
        if ((sType != QLatin1String("/XRef")) || xpart.listStreams.isEmpty()) {
            break;
        }

        // /W [ a b c ] field widths.
        qint32 nW0 = 0;
        qint32 nW1 = 0;
        qint32 nW2 = 0;
        {
            const qint32 nParts = xpart.listParts.count();
            const qint32 nWPos = xpart.listParts.indexOf(QLatin1String("/W"));
            if ((nWPos != -1) && ((nWPos + 1) < nParts) && (xpart.listParts.at(nWPos + 1) == QLatin1String("["))) {
                QList<qint32> listW;
                for (qint32 q = nWPos + 2; q < nParts; ++q) {
                    if (xpart.listParts.at(q) == QLatin1String("]")) {
                        break;
                    }
                    listW.append(xpart.listParts.at(q).toInt());
                }
                if (listW.count() >= 3) {
                    nW0 = listW.at(0);
                    nW1 = listW.at(1);
                    nW2 = listW.at(2);
                }
            }
        }

        const qint32 nRowLen = nW0 + nW1 + nW2;
        // Field widths are byte counts; anything over 8 is malformed (an offset never needs >8 bytes).
        if ((nRowLen <= 0) || (nW0 < 0) || (nW1 < 0) || (nW2 < 0) || (nW0 > 8) || (nW1 > 8) || (nW2 > 8)) {
            break;
        }

        const qint64 nSizeField = getFirstStringValueByKey(&(xpart.listParts), QLatin1String("/Size"), pPdStruct).var.toLongLong();

        // /Index [ start count start count ... ] (default: [ 0 Size ]).
        QList<qint64> listIndex;
        {
            const qint32 nParts = xpart.listParts.count();
            const qint32 nIdxPos = xpart.listParts.indexOf(QLatin1String("/Index"));
            if ((nIdxPos != -1) && ((nIdxPos + 1) < nParts) && (xpart.listParts.at(nIdxPos + 1) == QLatin1String("["))) {
                for (qint32 q = nIdxPos + 2; q < nParts; ++q) {
                    if (xpart.listParts.at(q) == QLatin1String("]")) {
                        break;
                    }
                    listIndex.append(xpart.listParts.at(q).toLongLong());
                }
            }
        }
        if (listIndex.count() < 2) {
            listIndex.clear();
            listIndex.append(0);
            listIndex.append((nSizeField > 0) ? nSizeField : 0);
        }

        // Decompress the cross-reference stream body and undo any predictor.
        const QStringList listFilters = _resolveFilterList(&(xpart.listParts), QLatin1String("/Filter"), pPdStruct);
        const QString sFilter = listFilters.isEmpty() ? QString() : listFilters.last();
        const HANDLE_METHOD hm = pdfFilterToHandleMethod(sFilter);

        qint32 nPredictor = 1;
        qint32 nColumns = 1;
        qint32 nColors = 1;
        qint32 nBpc = 8;
        {
            const XVARIANT vP = getFirstStringValueByKey(&(xpart.listParts), QLatin1String("/Predictor"), pPdStruct);
            if (!vP.var.isNull()) nPredictor = vP.var.toInt();
            const XVARIANT vC = getFirstStringValueByKey(&(xpart.listParts), QLatin1String("/Columns"), pPdStruct);
            if (!vC.var.isNull()) nColumns = vC.var.toInt();
            const XVARIANT vCo = getFirstStringValueByKey(&(xpart.listParts), QLatin1String("/Colors"), pPdStruct);
            if (!vCo.var.isNull()) nColors = vCo.var.toInt();
            const XVARIANT vB = getFirstStringValueByKey(&(xpart.listParts), QLatin1String("/BitsPerComponent"), pPdStruct);
            if (!vB.var.isNull()) nBpc = vB.var.toInt();
        }

        const STREAM &stream = xpart.listStreams.at(0);
        QByteArray baData;
        if ((stream.nOffset >= 0) && (stream.nOffset <= nFileSize) && (stream.nSize > 0) && (stream.nSize <= (nFileSize - stream.nOffset)) &&
            (stream.nSize <= nParserOutputLimit) && (stream.nSize <= (std::numeric_limits<qint32>::max)())) {
            QByteArray baRaw = read_array(stream.nOffset, stream.nSize);
            if (hm == HANDLE_METHOD_STORE) {
                baData = baRaw;
            } else {
                decompressPdfBuffer(baRaw, hm, nParserOutputLimit, &baData, pPdStruct);
                bProgressOwnerAlive = isPdStructLifetimeAlive(progressLifetime);
                if (!bProgressOwnerAlive) return {};
            }
        }

        if (nPredictor >= 2) {
            _applyPredictor(&baData, nPredictor, nColumns, nColors, nBpc);
        }

        const quint8 *pData = reinterpret_cast<const quint8 *>(baData.constData());
        const qint32 nDataSize = baData.size();
        qint64 nRow = 0;
        const qint32 nPairs = listIndex.count() / 2;

        for (qint32 s = 0; bProgressOwnerAlive && (s < nPairs) && XBinary::isPdStructNotCanceled(pPdStruct); ++s) {
            const qint64 nStartId = listIndex.at(s * 2);
            const qint64 nCountEntries = listIndex.at(s * 2 + 1);

            for (qint64 k = 0; k < nCountEntries; ++k) {
                if (((nRow + 1) * nRowLen) > nDataSize) {
                    break;
                }

                const qint64 nBase = nRow * nRowLen;
                const quint64 nField1 = (nW0 == 0) ? 1 : readBEValue(pData, nBase, nW0);  // entry type (default 1)
                const quint64 nField2 = readBEValue(pData, nBase + nW0, nW1);             // offset (type 1) / objstm id (type 2)
                const quint64 nObjId = static_cast<quint64>(nStartId + k);
                if (nCurrentXref == nXrefOffset) {
                    if (nField1 == 0) m_mapLatestDirect.insert(nObjId, -1);
                    if (nField1 == 1 && nField2 > 0 && nField2 < quint64(nFileSize)) {
                        m_mapLatestDirect.insert(nObjId, qint64(nField2));
                        m_mapLatestDirectGeneration.insert(nObjId, readBEValue(pData, nBase + nW0 + nW1, nW2));
                    }
                    if (nField1 == 2) m_mapLatestCompressed.insert(nObjId, qMakePair(nField2, readBEValue(pData, nBase + nW0 + nW1, nW2)));
                }

                if (nField1 == 1) {
                    const qint64 nObjOffset = static_cast<qint64>(nField2);
                    if ((nObjOffset > 0) && (nObjOffset < nFileSize) && (!stSeenIds.contains(nObjId))) {
                        OBJECT obj;
                        obj.nID = nObjId;
                        obj.nGen = 0;  // generation is re-parsed from the object header when needed (handleXpart)
                        obj.nOffset = nObjOffset;
                        obj.nSize = 0;
                        listResult.append(obj);
                        stSeenIds.insert(nObjId);
                    }
                }
                // Type 0 (free) and type 2 (compressed in an object stream) carry no direct file offset.

                ++nRow;
            }
        }

        const XVARIANT vPrev = getFirstStringValueByKey(&(xpart.listParts), QLatin1String("/Prev"), pPdStruct);
        nCurrentXref = (!vPrev.var.isNull()) ? vPrev.var.toLongLong() : -1;
    }

    // Only claim the file was handled as an xref stream when we actually recovered objects; otherwise
    // (corrupt/empty/undecodable body) the caller must still run the brute-force scan, which is always safe.
    if (pbIsXrefStream) {
        *pbIsXrefStream = !listResult.isEmpty();
    }

    // Order by file offset and derive per-object sizes (next-minus-this); the last stays 0 (unknown).
    if (!listResult.isEmpty()) {
        QMap<qint64, quint64> mapByOffset;
        const qint32 nCount = listResult.count();
        for (qint32 i = 0; i < nCount; ++i) {
            mapByOffset.insert(listResult.at(i).nOffset, listResult.at(i).nID);
        }

        listResult.clear();
        QMapIterator<qint64, quint64> iterator(mapByOffset);
        while (iterator.hasNext()) {
            iterator.next();
            OBJECT obj;
            obj.nOffset = iterator.key();
            obj.nID = iterator.value();
            obj.nGen = 0;  // generation is re-parsed from the object header when needed (handleXpart)
            obj.nSize = 0;
            listResult.append(obj);
        }

        const qint32 nFinal = listResult.count();
        for (qint32 i = 0; i < (nFinal - 1); ++i) {
            listResult[i].nSize = listResult[i + 1].nOffset - listResult[i].nOffset;
        }
    }

    return listResult;
}

bool XPDF::_applyPredictor(QByteArray *pbaData, qint32 nPredictor, qint32 nColumns, qint32 nColors, qint32 nBitsPerComponent)
{
    if (!pbaData) {
        return false;
    }

    if (nPredictor < 2) {
        return true;  // predictor 1 / none: nothing to undo
    }

    if ((nColumns <= 0) || (nColors <= 0) || (nBitsPerComponent <= 0)) {
        return false;
    }

    // Compute in 64-bit to avoid signed overflow on a hostile /Columns, then bound to a sane row size.
    const qint64 nBppWide = ((static_cast<qint64>(nColors) * nBitsPerComponent) + 7) / 8;
    const qint64 nRowLenWide = ((static_cast<qint64>(nColumns) * nColors * nBitsPerComponent) + 7) / 8;
    if ((nRowLenWide <= 0) || (nRowLenWide > (64 * 1024 * 1024))) {
        return false;
    }

    const qint32 nBpp = qMax<qint32>(1, static_cast<qint32>(nBppWide));
    const qint32 nRowLen = static_cast<qint32>(nRowLenWide);

    const QByteArray baIn = *pbaData;

    if (nPredictor == 2) {
        // TIFF predictor 2 (horizontal differencing); 8-bit components only.
        if (nBitsPerComponent != 8) {
            return false;
        }

        QByteArray baOut = baIn;
        const qint32 nRows = baIn.size() / nRowLen;
        for (qint32 r = 0; r < nRows; ++r) {
            const qint32 nRowBase = r * nRowLen;
            for (qint32 c = nBpp; c < nRowLen; ++c) {
                baOut[nRowBase + c] = static_cast<char>(static_cast<quint8>(baOut[nRowBase + c]) + static_cast<quint8>(baOut[nRowBase + c - nBpp]));
            }
        }

        *pbaData = baOut;
        return true;
    }

    // PNG predictors (>= 10): each row is prefixed by a one-byte filter type.
    const qint32 nStride = nRowLen + 1;
    const qint32 nRows = baIn.size() / nStride;

    QByteArray baOut;
    baOut.resize(nRows * nRowLen);

    QByteArray baPrev(nRowLen, '\0');

    for (qint32 r = 0; r < nRows; ++r) {
        const qint32 nInBase = r * nStride;
        const qint32 nFilter = static_cast<quint8>(baIn.at(nInBase));

        QByteArray baRow(nRowLen, '\0');
        for (qint32 c = 0; c < nRowLen; ++c) {
            baRow[c] = baIn.at(nInBase + 1 + c);
        }

        for (qint32 c = 0; c < nRowLen; ++c) {
            const qint32 nA = (c >= nBpp) ? static_cast<quint8>(baRow.at(c - nBpp)) : 0;
            const qint32 nB = static_cast<quint8>(baPrev.at(c));
            const qint32 nC = (c >= nBpp) ? static_cast<quint8>(baPrev.at(c - nBpp)) : 0;
            const qint32 nX = static_cast<quint8>(baRow.at(c));
            qint32 nV = nX;

            if (nFilter == 1) {
                nV = nX + nA;
            } else if (nFilter == 2) {
                nV = nX + nB;
            } else if (nFilter == 3) {
                nV = nX + ((nA + nB) >> 1);
            } else if (nFilter == 4) {
                const qint32 nP = nA + nB - nC;
                const qint32 nPa = qAbs(nP - nA);
                const qint32 nPb = qAbs(nP - nB);
                const qint32 nPc = qAbs(nP - nC);
                qint32 nPred = nA;
                if ((nPa <= nPb) && (nPa <= nPc)) {
                    nPred = nA;
                } else if (nPb <= nPc) {
                    nPred = nB;
                } else {
                    nPred = nC;
                }
                nV = nX + nPred;
            }

            baRow[c] = static_cast<char>(nV & 0xFF);
        }

        for (qint32 c = 0; c < nRowLen; ++c) {
            baOut[(r * nRowLen) + c] = baRow.at(c);
        }

        baPrev = baRow;
    }

    *pbaData = baOut;
    return true;
}

XBinary::OS_STRING XPDF::_readPDFString(qint64 nOffset, qint64 nSize, PDSTRUCT *pPdStruct)
{
    XBinary::OS_STRING result = {};

    result.nOffset = nOffset;

    qint64 nFileSize = getSize();
    if (nOffset < 0 || nOffset >= nFileSize) {
        return result;
    }

    if (nSize == -1) {
        nSize = nFileSize - nOffset;
    }

    if (nOffset + nSize > nFileSize) {
        nSize = nFileSize - nOffset;
    }

    if (nSize <= 0) {
        return result;
    }

    QByteArray baData = read_array(nOffset, nSize);
    const char *pData = baData.constData();
    qint32 nDataSize = baData.size();

    qint32 nPos = 0;
    for (; (nPos < nDataSize) && XBinary::isPdStructNotCanceled(pPdStruct); ++nPos) {
        quint8 nChar = static_cast<quint8>(pData[nPos]);
        if (isPdfStringTerminator(nChar)) {
            break;
        }
    }

    result.sString = QString::fromLatin1(pData, nPos);
    result.nSize = nPos;

    qint64 nNewOffset = nOffset + nPos;
    result.nSize += skipPDFEnding(&nNewOffset, pPdStruct);

    return result;
}

XBinary::OS_STRING XPDF::_readPDFStringPart_title(qint64 nOffset, qint64 nSize, PDSTRUCT *pPdStruct)
{
    XBinary::OS_STRING result = {};

    result.nOffset = nOffset;

    qint64 nFileSize = getSize();
    if (nOffset < 0 || nOffset >= nFileSize) {
        return result;
    }

    if (nSize == -1) {
        nSize = nFileSize - nOffset;
    }

    if (nOffset + nSize > nFileSize) {
        nSize = nFileSize - nOffset;
    }

    if (nSize <= 0) {
        return result;
    }

    QByteArray baData = read_array(nOffset, nSize);
    const char *pData = baData.constData();
    qint32 nDataSize = baData.size();

    qint32 nPos = 0;
    for (; (nPos < nDataSize) && XBinary::isPdStructNotCanceled(pPdStruct); ++nPos) {
        quint8 nChar = static_cast<quint8>(pData[nPos]);
        if (isPdfTitleTerminator(nChar)) {
            break;
        }
    }

    result.sString = QString::fromLatin1(pData, nPos);
    result.nSize = nPos;

    qint64 nNewOffset = nOffset + nPos;
    result.nSize += skipPDFEnding(&nNewOffset, pPdStruct);

    return result;
}

XBinary::OS_STRING XPDF::_readPDFStringPart(qint64 nOffset, PDSTRUCT *pPdStruct)
{
    XBinary::OS_STRING result = {};

    result.nOffset = nOffset;

    const qint64 nFileSize = getSize();
    if (nOffset < 0 || nOffset >= nFileSize) {
        return result;
    }

    qint64 nRemaining = nFileSize - nOffset;
    if (nRemaining <= 0) {
        return result;
    }

    qint64 nChunkSize = qMin<qint64>(512, nRemaining);
    QByteArray baData = read_array(nOffset, nChunkSize);
    const char *pData = baData.constData();
    qint32 nDataSize = baData.size();

    if (nDataSize <= 0) {
        return result;
    }

    const quint8 nChar = static_cast<quint8>(pData[0]);
    qint32 nTokenEnd = 0;
    bool bNeedFallbackWhitespace = false;

    if (nChar == '/') {
        bool bIsFirst = true;
        qint32 nPos = 0;
        for (; (nPos < nDataSize) && XBinary::isPdStructNotCanceled(pPdStruct); ++nPos) {
            const quint8 c = static_cast<quint8>(pData[nPos]);
            if (isPdfNameTerminator(c)) {
                break;
            }
            if (!bIsFirst && (c == '/')) {
                break;
            }
            bIsFirst = false;
        }
        result.sString = QString::fromLatin1(pData, nPos);
        nTokenEnd = nPos;
    } else if (nChar == '(') {
        result = _readPDFStringPart_str(nOffset, pPdStruct);
        bNeedFallbackWhitespace = true;
    } else if (nChar == '<') {
        if (nDataSize > 1 && static_cast<quint8>(pData[1]) == '<') {
            result.sString = QStringLiteral("<<");
            nTokenEnd = 2;
        } else {
            result = _readPDFStringPart_hex(nOffset, pPdStruct);
            bNeedFallbackWhitespace = true;
        }
    } else if (nChar == '>') {
        if (nDataSize > 1 && static_cast<quint8>(pData[1]) == '>') {
            result.sString = QStringLiteral(">>");
            nTokenEnd = 2;
        }
    } else if (nChar == '[') {
        result.sString = QStringLiteral("[");
        nTokenEnd = 1;
    } else if (nChar == ']') {
        result.sString = QStringLiteral("]");
        nTokenEnd = 1;
    } else {
        bool bSpace = false;
        qint32 nPos = 0;
        for (; (nPos < nDataSize) && XBinary::isPdStructNotCanceled(pPdStruct); ++nPos) {
            const quint8 c = static_cast<quint8>(pData[nPos]);
            if (isPdfValueTerminator(c)) {
                break;
            }
            if ((c == ' ') || (c == 9) || (c == 12)) {
                ++nPos;
                bSpace = true;
                break;
            }
        }
        result.sString = QString::fromLatin1(pData, bSpace ? (nPos - 1) : nPos);
        nTokenEnd = nPos;

        if (bSpace) {
            if ((nPos + 2) < nDataSize) {
                if ((pData[nPos] == '0') && (pData[nPos + 1] == ' ') && (pData[nPos + 2] == 'R')) {
                    result.sString = QString::fromLatin1(pData, nPos + 3);
                    nTokenEnd = nPos + 3;
                }
            } else {
                qint64 nSuffixRemaining = nFileSize - (nOffset + nPos);
                if (nSuffixRemaining >= 3) {
                    QByteArray baSuffix = read_array(nOffset + nPos, 3);
                    if (baSuffix.size() >= 3 && baSuffix.at(0) == '0' && baSuffix.at(1) == ' ' && baSuffix.at(2) == 'R') {
                        result.sString.append(QStringLiteral(" 0 R"));
                        nTokenEnd = nPos + 3;
                    }
                }
            }
        }
    }

    if (bNeedFallbackWhitespace) {
        qint64 nNewOffset = nOffset + result.nSize;
        result.nSize += skipPDFSpace(&nNewOffset, pPdStruct);
        result.nSize += skipPDFEnding(&nNewOffset, pPdStruct);
        return result;
    }

    // Consume ALL trailing PDF whitespace (NUL/TAB/LF/FF/CR/SP) in any order, so a "value\n  /NextKey"
    // layout (space then newline then spaces) doesn't leave the next read starting on whitespace -> empty
    // token -> premature dict end. The old skipSpace-then-skipEnding pair only handled "spaces then endings".
    qint32 nPos = nTokenEnd;
    while (nPos < nDataSize) {
        const quint8 nWsChar = static_cast<quint8>(pData[nPos]);
        if ((nWsChar == ' ') || (nWsChar == '\t') || (nWsChar == '\f') || (nWsChar == '\n') || (nWsChar == '\r') || (nWsChar == 0)) {
            ++nPos;
        } else {
            break;
        }
    }
    result.nSize = nPos;

    return result;
}

XBinary::OS_STRING XPDF::_readPDFStringPart_const(qint64 nOffset, PDSTRUCT *pPdStruct)
{
    XBinary::OS_STRING result = {};

    result.nOffset = nOffset;

    const qint64 nFileSize = getSize();
    if (nOffset < 0 || nOffset >= nFileSize) {
        return result;
    }

    qint64 nChunkSize = qMin<qint64>(256, nFileSize - nOffset);
    QByteArray baData = read_array(nOffset, nChunkSize);
    const char *pData = baData.constData();
    qint32 nDataSize = baData.size();

    qint32 nPos = 0;
    bool bIsFirst = true;
    for (; (nPos < nDataSize) && XBinary::isPdStructNotCanceled(pPdStruct); ++nPos) {
        const quint8 nChar = static_cast<quint8>(pData[nPos]);

        if (isPdfNameTerminator(nChar)) {
            break;
        }

        if (!bIsFirst && (nChar == '/')) {
            break;
        }

        bIsFirst = false;
    }

    result.sString = QString::fromLatin1(pData, nPos);
    result.nSize = nPos;

    return result;
}

XBinary::OS_STRING XPDF::_readPDFStringPart_str(qint64 nOffset, PDSTRUCT *pPdStruct)
{
    XBinary::OS_STRING result = {};

    result.nOffset = nOffset;

    const qint64 nFileSize = getSize();
    if (nOffset < 0 || nOffset >= nFileSize) {
        return result;
    }

    qint64 nRemaining = nFileSize - nOffset;
    if (nRemaining <= 0) {
        return result;
    }

    const qint64 CHUNK_SIZE = 4096;
    qint64 nChunkSize = qMin(CHUNK_SIZE, nRemaining);
    QByteArray baData = read_array(nOffset, nChunkSize);
    const quint8 *pBuf = reinterpret_cast<const quint8 *>(baData.constData());
    qint32 nBufSize = baData.size();
    qint64 nBufFileOffset = nOffset;
    qint32 nBufPos = 0;

    bool bStart = false;
    bool bEnd = false;
    bool bUnicode = false;
    bool bBSlash = false;
    qint32 nDepth = 0;  // balanced nested-parenthesis depth (ISO 32000 7.3.4.2)

    while (XBinary::isPdStructNotCanceled(pPdStruct)) {
        if (nBufPos >= nBufSize) {
            qint64 nNewOffset = nBufFileOffset + nBufSize;
            qint64 nNewRemaining = nFileSize - nNewOffset;
            if (nNewRemaining <= 0) break;
            nChunkSize = qMin(CHUNK_SIZE, nNewRemaining);
            baData = read_array(nNewOffset, nChunkSize);
            pBuf = reinterpret_cast<const quint8 *>(baData.constData());
            nBufSize = baData.size();
            nBufFileOffset = nNewOffset;
            nBufPos = 0;
            if (nBufSize <= 0) break;
        }

        // Safety cap for a malformed unterminated '(' so we don't swallow the rest of the file. Checked in BOTH
        // the ASCII and UTF-16BE (bUnicode) paths -- a "(" + BOM + huge unclosed body must not grow without bound.
        if (result.nSize > (32 * 1024 * 1024)) {
            break;
        }

        if (!bUnicode) {
            const quint8 nChar = pBuf[nBufPos];

            // A "(...)" literal may legally contain NUL/CR/LF bytes (binary strings such as the encryption
            // /O //U). Only stop at a terminator BEFORE the opening '(' (stray leading bytes); inside the
            // string, only the matching unescaped ')' ends it -- otherwise the tokenizer desyncs on binary.
            if (!bStart && isPdfStringTerminator(nChar)) {
                break;
            }

            if (!bStart) {
                if (nChar == '(') {
                    bStart = true;
                    qint64 nBomFilePos = nBufFileOffset + nBufPos + 1;
                    if ((nBomFilePos + 1) < nFileSize) {
                        quint8 nByte1, nByte2;
                        if (nBufPos + 2 < nBufSize) {
                            nByte1 = pBuf[nBufPos + 1];
                            nByte2 = pBuf[nBufPos + 2];
                        } else {
                            QByteArray baBOM = read_array(nBomFilePos, 2);
                            nByte1 = (baBOM.size() >= 1) ? static_cast<quint8>(baBOM.at(0)) : 0;
                            nByte2 = (baBOM.size() >= 2) ? static_cast<quint8>(baBOM.at(1)) : 0;
                        }
                        if ((nByte1 == 0xFE) && (nByte2 == 0xFF)) {
                            bUnicode = true;
                            result.nSize += 2;
                            nBufPos += 2;
                        }
                    }
                    result.sString.append('(');
                } else {
                    if (bBSlash) {
                        bBSlash = false;
                    }
                    result.sString.append(QLatin1Char(static_cast<char>(nChar)));
                }
            } else if ((nChar == '(') && (!bBSlash)) {
                ++nDepth;
                result.sString.append('(');
            } else if ((nChar == ')') && (!bBSlash)) {
                result.sString.append(')');
                if (nDepth > 0) {
                    --nDepth;
                } else {
                    bEnd = true;
                }
            } else if (nChar == '\\') {
                bBSlash = true;
            } else {
                if (bBSlash) {
                    bBSlash = false;
                }
                result.sString.append(QLatin1Char(static_cast<char>(nChar)));
            }
            ++result.nSize;
            ++nBufPos;
        } else {
            if (nBufPos + 1 >= nBufSize) {
                qint64 nNewOffset = nBufFileOffset + nBufPos;
                qint64 nNewRemaining = nFileSize - nNewOffset;
                if (nNewRemaining < 2) break;
                nChunkSize = qMin(CHUNK_SIZE, nNewRemaining);
                baData = read_array(nNewOffset, nChunkSize);
                pBuf = reinterpret_cast<const quint8 *>(baData.constData());
                nBufSize = baData.size();
                nBufFileOffset = nNewOffset;
                nBufPos = 0;
                if (nBufSize < 2) break;
            }

            const quint16 nWord = (static_cast<quint16>(pBuf[nBufPos]) << 8) | pBuf[nBufPos + 1];

            if (((nWord >> 8) == '(') && (!bBSlash)) {
                ++nDepth;
                result.sString.append('(');
                ++result.nSize;
            } else if (((nWord >> 8) == ')') && (!bBSlash)) {
                result.sString.append(')');
                ++result.nSize;
                if (nDepth > 0) {
                    --nDepth;
                } else {
                    bEnd = true;
                }
            } else if (nWord == '\\') {
                bBSlash = true;
                nBufPos += 2;
                result.nSize += 2;
                continue;
            } else if (bBSlash && (nWord == 0x6e29)) {  // 'n' ')'
                bBSlash = false;
                result.sString.append(')');
                ++result.nSize;
                bEnd = true;
            } else {
                if (bBSlash) {
                    bBSlash = false;
                }
                result.sString.append(QChar(nWord));
                nBufPos += 2;
                result.nSize += 2;
                continue;
            }

            ++nBufPos;
        }

        if (bStart && bEnd) {
            break;
        }
    }

    return result;
}

XBinary::OS_STRING XPDF::_readPDFStringPart_val(qint64 nOffset, PDSTRUCT *pPdStruct)
{
    XBinary::OS_STRING result = {};

    result.nOffset = nOffset;

    const qint64 nFileSize = getSize();
    if (nOffset < 0 || nOffset >= nFileSize) {
        return result;
    }

    qint64 nRemaining = nFileSize - nOffset;
    if (nRemaining <= 0) {
        return result;
    }

    qint64 nChunkSize = qMin<qint64>(256, nRemaining);
    QByteArray baData = read_array(nOffset, nChunkSize);
    const char *pData = baData.constData();
    qint32 nDataSize = baData.size();

    bool bSpace = false;
    qint32 nPos = 0;

    for (; (nPos < nDataSize) && XBinary::isPdStructNotCanceled(pPdStruct); ++nPos) {
        const quint8 nChar = static_cast<quint8>(pData[nPos]);

        if (isPdfValueTerminator(nChar)) {
            break;
        }

        if ((nChar == ' ') || (nChar == 9) || (nChar == 12)) {
            ++nPos;
            bSpace = true;
            break;
        }
    }

    result.sString = QString::fromLatin1(pData, bSpace ? (nPos - 1) : nPos);
    result.nSize = nPos;

    if (bSpace) {
        if ((nPos + 2) < nDataSize) {
            if ((pData[nPos] == '0') && (pData[nPos + 1] == ' ') && (pData[nPos + 2] == 'R')) {
                result.sString.append(QLatin1String(" 0 R"));
                result.nSize += 3;
            }
        } else {
            qint64 nSuffixRemaining = nFileSize - (nOffset + result.nSize);
            if (nSuffixRemaining >= 3) {
                const QString sSuffix = read_ansiString(nOffset + result.nSize, 3);
                if (sSuffix == QLatin1String("0 R")) {
                    result.sString.append(QLatin1String(" 0 R"));
                    result.nSize += 3;
                }
            }
        }
    }

    return result;
}

XBinary::OS_STRING XPDF::_readPDFStringPart_hex(qint64 nOffset, PDSTRUCT *pPdStruct)
{
    XBinary::OS_STRING result = {};

    result.nOffset = nOffset;

    const qint64 nFileSize = getSize();
    if (nOffset < 0 || nOffset >= nFileSize) {
        return result;
    }

    qint64 nRemaining = nFileSize - nOffset;
    if (nRemaining <= 0) {
        return result;
    }

    const quint8 nFirst = read_uint8(nOffset);
    if (nFirst != '<') {
        return result;
    }

    qint64 nChunkSize = qMin<qint64>(65536, nRemaining);
    QByteArray baData = read_array(nOffset, nChunkSize);
    const char *pData = baData.constData();
    qint32 nDataSize = baData.size();

    qint32 nPos = 0;
    for (; (nPos < nDataSize) && XBinary::isPdStructNotCanceled(pPdStruct); ++nPos) {
        if (static_cast<quint8>(pData[nPos]) == '>') {
            ++nPos;
            break;
        }
    }

    result.sString = QString::fromLatin1(pData, nPos);
    result.nSize = nPos;

    if ((nPos == nDataSize) && (static_cast<quint8>(pData[nDataSize - 1]) != '>')) {
        qint64 nNextOffset = nOffset + nChunkSize;
        while ((nNextOffset < nFileSize) && XBinary::isPdStructNotCanceled(pPdStruct)) {
            qint64 nNextChunk = qMin<qint64>(65536, nFileSize - nNextOffset);
            QByteArray baNext = read_array(nNextOffset, nNextChunk);
            const char *pNext = baNext.constData();
            qint32 nNextSize = baNext.size();

            if (nNextSize <= 0) {
                break;
            }

            qint32 nNextPos = 0;
            for (; nNextPos < nNextSize; ++nNextPos) {
                if (static_cast<quint8>(pNext[nNextPos]) == '>') {
                    ++nNextPos;
                    break;
                }
            }

            result.sString.append(QString::fromLatin1(pNext, nNextPos));
            result.nSize += nNextPos;

            if ((nNextPos < nNextSize) || ((nNextPos > 0) && (static_cast<quint8>(pNext[nNextPos - 1]) == '>'))) {
                break;
            }

            nNextOffset += nNextChunk;
        }
    }

    return result;
}

QList<XBinary::MAPMODE> XPDF::getMapModesList()
{
    QList<MAPMODE> listResult;

    listResult.append(MAPMODE_DATA);
    listResult.append(MAPMODE_OBJECTS);
    listResult.append(MAPMODE_STREAMS);

    return listResult;
}

XBinary::_MEMORY_MAP XPDF::getMemoryMap(MAPMODE mapMode, PDSTRUCT *pPdStruct)
{
    XBinary::_MEMORY_MAP result = {};

    if (mapMode == MAPMODE_UNKNOWN) {
        mapMode = MAPMODE_DATA;
    }

    if (mapMode == MAPMODE_OBJECTS) {
        result = _getMemoryMap(FILEPART_SIGNATURE | FILEPART_OBJECT | FILEPART_FOOTER | FILEPART_TABLE | FILEPART_OVERLAY, pPdStruct);
    } else if (mapMode == MAPMODE_STREAMS) {
        result = _getMemoryMap(FILEPART_STREAM, pPdStruct);
    } else if (mapMode == MAPMODE_DATA) {
        result = _getMemoryMap(FILEPART_DATA | FILEPART_OVERLAY, pPdStruct);
    } else {
        // Any mode not advertised by getMapModesList still yields a valid single-region map instead of a blank one.
        result = _getMemoryMap(FILEPART_DATA | FILEPART_OVERLAY, pPdStruct);
    }

    return result;
}

void XPDF::resetRTSNCache()
{
    m_rtsnGeneration = getDeviceGeneration();
    m_rtsnCovered = 0;
    m_rtsnFound = false;
}

qint64 XPDF::findStartxrefAndRTSN(qint64 offset, PDSTRUCT *pd)
{
    static const QByteArray marker("obj\r<< \r/Filter /RTSN_secure \r/V 1 \r/pw (BLUEMOON)\r>> \rendobj");
    static const QByteArray xref("startxref");
    PDSTRUCT empty = createPdStruct();
    if (!pd) pd = &empty;
    const PDSTRUCTLIFETIME lifetime = retainPdStructLifetime(pd);
    QPointer<XPDF> guardedThis(this);
    QPointer<QIODevice> device(getDevice());
    if (!device || !isPdStructLifetimeAlive(lifetime) || !isPdStructNotCanceled(pd)) return -1;
    refreshDeviceCaches();
    if (m_rtsnGeneration != getDeviceGeneration()) resetRTSNCache();
    const qint64 size = getSize();
    const quint64 generation = getDeviceGeneration();
    qint64 pos = qMin(offset, m_rtsnCovered);
    const qint64 chunk = 65536;
    while (pos < size && guardedThis && device && isPdStructLifetimeAlive(lifetime) && isPdStructNotCanceled(pd)) {
        const qint64 core = qMin(chunk, size - pos);
        const qint64 count = qMin(size - pos, core + marker.size() - 1);
        QByteArray bytes = read_array_process(pos, count, pd);
        if (!guardedThis || !device || !isPdStructLifetimeAlive(lifetime)) return -1;
        if (!isPdStructNotCanceled(pd)) return -1;
        if (getDevice() != device || getDeviceGeneration() != generation) return -1;
        if (bytes.size() != count) {
            resetRTSNCache();
            return find_signature(offset, -1, "'startxref'", nullptr, pd);
        }
        if (bytes.indexOf(marker) >= 0) m_rtsnFound = true;
        if (pos <= m_rtsnCovered) m_rtsnCovered = qMax(m_rtsnCovered, pos + core);
        const qint64 from = qMax<qint64>(0, offset - pos);
        const int found = from <= bytes.size() ? bytes.indexOf(xref, (int)from) : -1;
        if (found >= 0) return pos + found;
        pos += core;
    }
    return -1;
}

qint32 XPDF::getRTSNSecureMarkerStatus()
{
    refreshDeviceCaches();
    if (m_rtsnGeneration != getDeviceGeneration()) resetRTSNCache();
    if (m_rtsnFound) return 1;
    return m_rtsnCovered >= getSize() && getSize() >= 0 ? 0 : -1;
}

QList<XPDF::STARTHREF> XPDF::findStartxrefs(qint64 nOffset, PDSTRUCT *pPdStruct)
{
    QList<XPDF::STARTHREF> listResult;

    const qint64 nFileSize = getSize();

    while (XBinary::isPdStructNotCanceled(pPdStruct)) {
        qint64 nStartXref = findStartxrefAndRTSN(nOffset, pPdStruct);
        if (nStartXref == -1) {
            break;
        }

        qint64 nCurrent = nStartXref;

        OS_STRING osStartXref = _readPDFString(nCurrent, 20, pPdStruct);
        nCurrent += osStartXref.nSize;

        OS_STRING osOffset = _readPDFString(nCurrent, 20, pPdStruct);
        qint64 nTargetOffset = osOffset.sString.toLongLong();

        OS_STRING osHref = _readPDFString(nTargetOffset, 20, pPdStruct);
        bool bIsXref = _isXref(osHref.sString);
        bool bIsObject = _isObject(osHref.sString);

        if ((bIsXref || bIsObject) && (nTargetOffset < nCurrent)) {
            nCurrent += osOffset.nSize;

            OS_STRING osEnd = _readPDFString(nCurrent, 20, pPdStruct);

            if (osEnd.sString.startsWith(QStringLiteral("%%EOF"))) {
                nCurrent += 5;

                if ((nCurrent < nFileSize) && (read_uint8(nCurrent) == 13)) {
                    ++nCurrent;
                }
                if ((nCurrent < nFileSize) && (read_uint8(nCurrent) == 10)) {
                    ++nCurrent;
                }

                STARTHREF record = {};
                record.nXrefOffset = nTargetOffset;
                record.nFooterOffset = nStartXref;
                record.nFooterSize = nCurrent - nStartXref;
                record.bIsObject = bIsObject;
                record.bIsXref = bIsXref;
                listResult.append(record);

                if (osEnd.sString.size() != 5) {
                    break;
                }

                OS_STRING osAppend = _readPDFString(nCurrent, 20, pPdStruct);
                if ((!_isObject(osAppend.sString)) && (!_isComment(osAppend.sString)) && (!_isXref(osAppend.sString))) {
                    break;
                }
            }
        }

        nOffset = nStartXref + 10;
    }

    return listResult;
}

XPDF::XPART XPDF::handleXpart(qint64 nOffset, qint32 nID, qint32 nPartLimit, PDSTRUCT *pPdStruct, bool bResolveStreams, const QMap<quint64, qint64> *pMapObjOffsets)
{
    XPART result = {};
    result.nOffset = nOffset;
    result.nID = nID;

    QString sLength;
    bool bLength = false;

    const qint64 nFileSize = getSize();

    while (XBinary::isPdStructNotCanceled(pPdStruct)) {
        bool bStop = false;
        OS_STRING osString = _readPDFStringPart_title(nOffset, 20, pPdStruct);

        if (result.nID == 0) {
            result.nID = getObjectID(osString.sString);
        }

        nOffset += osString.nSize;

        if (_isObject(osString.sString)) {
            result.nGen = static_cast<quint32>(getObjectGen(osString.sString));
            qint32 nObj = 0;
            qint32 nCol = 0;
            qint32 nPartCount = 0;
            result.listParts.reserve(32);
            while (XBinary::isPdStructNotCanceled(pPdStruct)) {
                OS_STRING osStringPart = _readPDFStringPart(nOffset, pPdStruct);

                if ((nPartCount < nPartLimit) || (nPartLimit == -1)) {
                    result.listParts.append(osStringPart.sString);
                    ++nPartCount;
                } else {
                    bStop = true;
                    break;
                }

                nOffset += osStringPart.nSize;

                if (osStringPart.sString.isEmpty()) {
                    break;
                }

                const QString &sTok = osStringPart.sString;

                // Dictionary/array nesting via exact delimiter tokens (matching only "<<"/">>" avoids
                // an empty hex string "<>" being mistaken for a dictionary open).
                if (sTok == QLatin1String("<<")) {
                    ++nObj;
                } else if (sTok == QLatin1String(">>")) {
                    --nObj;
                } else if (sTok == QLatin1String("[")) {
                    ++nCol;
                } else if (sTok == QLatin1String("]")) {
                    --nCol;
                }

                // Capture the token following /Length regardless of its shape (fixes 1-2 digit direct
                // lengths and the fused indirect "N G R" form, which the old length/depth chain skipped).
                if (bLength) {
                    bLength = false;
                    sLength = sTok;
                } else if (sTok == QLatin1String("/Length")) {
                    bLength = true;
                }

                if ((nObj == 0) && (nCol == 0)) {
                    break;
                }
            }

            if (bStop) {
                break;
            }
        } else if (osString.sString == QLatin1String("stream")) {
            // Dict-only callers (getParts -> getValuesByKey) have everything they need once the
            // dictionary is captured; skip the expensive stream body sizing entirely.
            if (!bResolveStreams) {
                break;
            }

            STREAM stream = {};
            stream.nOffset = nOffset;
            bool bHasStreamSize = false;

            bool bIndirectLength = false;

            if (_isIndirectRef(sLength)) {
                // Fused "N G R" token -- the common generation-0 case (e.g. "/Length 128 0 R"), which the
                // old split-token matcher never recognised, silently dropping the stream and derailing parsing.
                bIndirectLength = true;
            } else {
                bool bLengthTokenIsNumber = false;
                qint64 nLengthToken = sLength.section(" ", 0, 0).toLongLong(&bLengthTokenIsNumber);

                if (bLengthTokenIsNumber) {
                    qint32 nPartsCount = result.listParts.count();
                    for (qint32 nP = 0; nP < nPartsCount - 2; nP++) {
                        if ((result.listParts.at(nP) == QString::number(nLengthToken)) && (result.listParts.at(nP + 2) == QLatin1String("R"))) {
                            if ((nP > 0) && (result.listParts.at(nP - 1) == QLatin1String("/Length"))) {
                                bIndirectLength = true;
                                sLength = result.listParts.at(nP) + " " + result.listParts.at(nP + 1) + " R";
                                break;
                            }
                        }
                    }
                }
            }

            if (!bIndirectLength) {
                bool bOk = false;
                qint64 nStreamSize = sLength.toLongLong(&bOk);

                if (bOk && (nStreamSize >= 0)) {
                    stream.nSize = nStreamSize;
                    bHasStreamSize = true;
                }
            } else if (sLength.section(" ", 2, 2) == QLatin1String("R")) {
                quint64 nRefId = static_cast<quint64>(sLength.section(" ", 0, 0).toLongLong());
                qint64 nObjectOffset = resolveObjectOffset(nRefId, pMapObjOffsets, nOffset, pPdStruct);

                if (nObjectOffset != -1) {
                    qint64 nTmp = nObjectOffset;
                    skipPDFString(&nTmp, pPdStruct);
                    OS_STRING osLen = _readPDFStringPart_val(nTmp, pPdStruct);

                    bool bOk = false;
                    qint64 nStreamSize = osLen.sString.toLongLong(&bOk);

                    if (bOk && (nStreamSize >= 0)) {
                        stream.nSize = nStreamSize;
                        bHasStreamSize = true;
                    }
                }
            }

            // Validate the declared size against the real 'endstream' keyword. A wrong, overshooting or
            // unresolved /Length is repaired from 'endstream' instead of derailing the object parse.
            if (bHasStreamSize) {
                if (stream.nSize > (nFileSize - stream.nOffset)) {
                    bHasStreamSize = false;  // overshoot
                } else {
                    qint64 nProbe = stream.nOffset + stream.nSize;
                    qint64 nWindow = qMin<qint64>(nFileSize - nProbe, 40);
                    if ((nWindow <= 0) || (find_ansiString(nProbe, nWindow, "endstream", pPdStruct) == -1)) {
                        bHasStreamSize = false;  // /Length does not line up with endstream
                    }
                }
            }

            if (!bHasStreamSize) {
                qint64 nEndStream = find_ansiString(stream.nOffset, nFileSize - stream.nOffset, "endstream", pPdStruct);

                if (nEndStream != -1) {
                    qint64 nBodyEnd = nEndStream;
                    if ((nBodyEnd > stream.nOffset) && (read_uint8(nBodyEnd - 1) == 10)) --nBodyEnd;
                    if ((nBodyEnd > stream.nOffset) && (read_uint8(nBodyEnd - 1) == 13)) --nBodyEnd;

                    stream.nSize = nBodyEnd - stream.nOffset;
                    bHasStreamSize = true;

                    nOffset = nEndStream + 9;  // length of "endstream"
                    skipPDFEnding(&nOffset, pPdStruct);
                    result.listStreams.append(stream);
                    continue;
                } else {
                    break;
                }
            }

            nOffset += stream.nSize;
            skipPDFEnding(&nOffset, pPdStruct);
            result.listStreams.append(stream);
        } else if (osString.sString == QLatin1String("endstream")) {
        } else if (_isEndObject(osString.sString)) {
            break;
        } else if (osString.sString.isEmpty()) {
            break;
        }
    }

    result.nSize = nOffset - result.nOffset;

    return result;
}

qint64 XPDF::resolveObjectOffset(quint64 nID, const QMap<quint64, qint64> *pMapObjOffsets, qint64 nHint, PDSTRUCT *pPdStruct)
{
    // Fast path: the object-number -> offset index built once per structural scan (O(log K)).
    if (pMapObjOffsets && pMapObjOffsets->contains(nID)) {
        return pMapObjOffsets->value(nID);
    }

    // Fallback: a bounded scan for "N 0 obj" near the hint (forward, then a bounded window before it).
    // The old code ended with an unconditional find_ansiString(0,-1) per stream, which is O(K*N).
    const qint64 nFileSize = getSize();
    const qint64 nHintClamped = qBound<qint64>(0, nHint, nFileSize);

    qint64 nForwardSize = qMin<qint64>(1048576, nFileSize - nHintClamped);
    qint64 nFound = findObjectHeaderInRange(nID, nHintClamped, nForwardSize, pPdStruct);

    if (nFound == -1) {
        const qint64 nBackStart = qMax<qint64>(0, nHintClamped - 1048576);
        const qint64 nBackSize = qMax<qint64>(0, nHintClamped - nBackStart);
        nFound = findObjectHeaderInRange(nID, nBackStart, nBackSize, pPdStruct);
    }

    return nFound;
}

qint64 XPDF::findObjectHeaderInRange(quint64 nID, qint64 nStart, qint64 nSize, PDSTRUCT *pPdStruct)
{
    if (nSize <= 0) {
        return -1;
    }

    const QString sNeedle = QString::number(nID) + " 0 obj";
    const qint64 nEnd = nStart + nSize;
    qint64 nSearchFrom = nStart;

    while (XBinary::isPdStructNotCanceled(pPdStruct)) {
        const qint64 nRemain = nEnd - nSearchFrom;
        if (nRemain <= 0) {
            break;
        }

        const qint64 nHit = find_ansiString(nSearchFrom, nRemain, sNeedle, pPdStruct);
        if (nHit == -1) {
            break;
        }

        // Reject a prefix match: the object-number digits must not be preceded by another digit
        // (so id 12 does not match inside "112 0 obj").
        bool bBoundary = (nHit == 0);
        if (!bBoundary) {
            const quint8 nPrev = read_uint8(nHit - 1);
            bBoundary = !((nPrev >= '0') && (nPrev <= '9'));
        }

        if (bBoundary) {
            return nHit;
        }

        nSearchFrom = nHit + 1;  // step past the false match and keep looking within the window
    }

    return -1;
}

bool XPDF::_isObject(const QString &sString)
{
    // Recognise an object header "N G obj" at the start of the string, even when the dictionary
    // is glued to the keyword on the same physical line ("1 0 obj<</Type/Page>>"). Rejects "endobj".
    const qint32 nLen = sString.size();
    qint32 nI = 0;

    while ((nI < nLen) && ((sString.at(nI) == QChar(' ')) || (sString.at(nI) == QChar('\t')))) ++nI;

    qint32 nDigits = 0;
    while ((nI < nLen) && (sString.at(nI) >= QChar('0')) && (sString.at(nI) <= QChar('9'))) {
        ++nI;
        ++nDigits;
    }
    if (nDigits == 0) return false;

    if ((nI >= nLen) || !((sString.at(nI) == QChar(' ')) || (sString.at(nI) == QChar('\t')))) return false;
    while ((nI < nLen) && ((sString.at(nI) == QChar(' ')) || (sString.at(nI) == QChar('\t')))) ++nI;

    nDigits = 0;
    while ((nI < nLen) && (sString.at(nI) >= QChar('0')) && (sString.at(nI) <= QChar('9'))) {
        ++nI;
        ++nDigits;
    }
    if (nDigits == 0) return false;

    if ((nI >= nLen) || !((sString.at(nI) == QChar(' ')) || (sString.at(nI) == QChar('\t')))) return false;
    while ((nI < nLen) && ((sString.at(nI) == QChar(' ')) || (sString.at(nI) == QChar('\t')))) ++nI;

    if ((nI + 3) > nLen) return false;
    if (!((sString.at(nI) == QChar('o')) && (sString.at(nI + 1) == QChar('b')) && (sString.at(nI + 2) == QChar('j')))) return false;
    nI += 3;

    if (nI < nLen) {
        const QChar cNext = sString.at(nI);
        const bool bBoundary = (cNext == QChar(' ')) || (cNext == QChar('\t')) || (cNext == QChar('\r')) || (cNext == QChar('\n')) || (cNext == QChar('<')) ||
                               (cNext == QChar('[')) || (cNext == QChar('(')) || (cNext == QChar('/')) || (cNext == QChar('%'));
        if (!bBoundary) return false;
    }

    return true;
}

bool XPDF::_isIndirectRef(const QString &sString)
{
    // "N G R" fused into a single token (e.g. "128 0 R").
    if (sString.isEmpty()) return false;
    if (!((sString.at(0) >= QChar('0')) && (sString.at(0) <= QChar('9')))) return false;
    if (sString.section(QChar(' '), 2, 2) != QLatin1String("R")) return false;

    bool bOkId = false;
    bool bOkGen = false;
    sString.section(QChar(' '), 0, 0).toLongLong(&bOkId);
    sString.section(QChar(' '), 1, 1).toLongLong(&bOkGen);

    return bOkId && bOkGen;
}

bool XPDF::_isString(const QString &sString)
{
    return sString.size() >= 2 && sString.front() == QChar('(') && sString.back() == QChar(')');
}

bool XPDF::_isHex(const QString &sString)
{
    return sString.size() >= 2 && sString.front() == QChar('<') && sString.back() == QChar('>') && sString.at(0) != sString.at(1);
}

bool XPDF::_isDateTime(const QString &sString)
{
    bool bResult = false;

    qint32 nSize = sString.size();
    if (nSize >= 18) {
        if (sString.startsWith("(D:") && (sString.at(nSize - 1) == QChar(')'))) {
            bResult = true;
        }
    }

    return bResult;
}

bool XPDF::_isEndObject(const QString &sString)
{
    return sString.trimmed() == QLatin1String("endobj");
}

bool XPDF::_isComment(const QString &sString)
{
    return !sString.isEmpty() && sString.at(0) == QChar('%');
}

bool XPDF::_isXref(const QString &sString)
{
    return sString.startsWith(QLatin1String("xref")) && (sString.size() == 4 || sString.at(4) == QChar(' '));
}

QString XPDF::_getCommentString(const QString &sString)
{
    QString sResult;

    if (!sString.isEmpty() && (sString.at(0) == QChar('%'))) {
        sResult = sString.mid(1);
    }

    return sResult;
}

QString XPDF::_getString(const QString &sString)
{
    QString sResult;

    qint32 nSize = sString.size();
    if (nSize >= 2) {
        sResult = sString.mid(1, nSize - 2);
    }

    return sResult;
}

QString XPDF::_getHex(const QString &sString)
{
    QString sResult;

    qint32 nSize = sString.size();
    if (nSize >= 2) {
        sResult = sString.mid(1, nSize - 2);
    }

    return sResult;
}

QDateTime XPDF::_getDateTime(const QString &sString)
{
    QDateTime result;

    // PDF date: (D:YYYYMMDDHHmmSSOHH'mm') where O in {+,-,Z}; everything after the year is optional.
    QString sDate = sString.section(QChar(':'), 1, -1);
    sDate = sDate.section(QChar(')'), 0, 0).trimmed();

    qint32 nTzSign = 0;
    qint32 nTzHour = 0;
    qint32 nTzMin = 0;
    qint32 nTzPos = -1;

    for (qint32 i = 0; i < sDate.size(); ++i) {
        const QChar c = sDate.at(i);
        if ((c == QChar('+')) || (c == QChar('-')) || (c == QChar('Z')) || (c == QChar('z'))) {
            nTzPos = i;
            break;
        }
    }

    QString sDigitsPart = sDate;

    if (nTzPos != -1) {
        sDigitsPart = sDate.left(nTzPos);
        const QChar cSign = sDate.at(nTzPos);
        if (cSign == QChar('+')) {
            nTzSign = 1;
        } else if (cSign == QChar('-')) {
            nTzSign = -1;
        }
        QString sTz = sDate.mid(nTzPos + 1);
        sTz.remove(QChar('\''));
        if (sTz.size() >= 2) nTzHour = sTz.left(2).toInt();
        if (sTz.size() >= 4) nTzMin = sTz.mid(2, 2).toInt();
    }

    QString sClean;
    for (qint32 i = 0; i < sDigitsPart.size(); ++i) {
        if (sDigitsPart.at(i).isDigit()) {
            sClean.append(sDigitsPart.at(i));
        }
    }

    if (sClean.size() < 4) {
        return result;
    }

    const qint32 nYear = sClean.mid(0, 4).toInt();
    qint32 nMonth = (sClean.size() >= 6) ? sClean.mid(4, 2).toInt() : 1;
    qint32 nDay = (sClean.size() >= 8) ? sClean.mid(6, 2).toInt() : 1;
    const qint32 nHour = (sClean.size() >= 10) ? sClean.mid(8, 2).toInt() : 0;
    const qint32 nMin = (sClean.size() >= 12) ? sClean.mid(10, 2).toInt() : 0;
    const qint32 nSec = (sClean.size() >= 14) ? sClean.mid(12, 2).toInt() : 0;

    if (nMonth < 1) nMonth = 1;
    if (nMonth > 12) nMonth = 12;
    if (nDay < 1) nDay = 1;
    if (nDay > 31) nDay = 31;

    const QDate date(nYear, nMonth, nDay);
    const QTime time(qBound(0, nHour, 23), qBound(0, nMin, 59), qBound(0, nSec, 59));

    if (!date.isValid() || !time.isValid()) {
        return result;
    }

    const qint32 nOffsetSec = nTzSign * ((nTzHour * 3600) + (nTzMin * 60));
    result = QDateTime(date, time, QTimeZone(nOffsetSec));  // fixed UTC-offset zone (available on Qt5 and Qt6)

    return result;
}

qint32 XPDF::getObjectID(const QString &sString)
{
    qint64 n = 0;
    bool bNeg = false;
    qint32 nI = 0;
    const qint32 nLen = sString.size();
    if (nI < nLen && sString.at(nI) == QChar('-')) {
        bNeg = true;
        ++nI;
    }
    for (; nI < nLen; ++nI) {
        const QChar c = sString.at(nI);
        if (c < QChar('0') || c > QChar('9')) break;
        n = n * 10 + (c.unicode() - '0');
    }
    if (bNeg) n = -n;
    return static_cast<qint32>(n);
}

qint32 XPDF::getObjectGen(const QString &sString)
{
    const qint32 nLen = sString.size();
    qint32 nI = 0;

    // Skip the object number (optional '-' then digits).
    if ((nI < nLen) && (sString.at(nI) == QChar('-'))) {
        ++nI;
    }
    while ((nI < nLen) && (sString.at(nI) >= QChar('0')) && (sString.at(nI) <= QChar('9'))) {
        ++nI;
    }
    // Skip whitespace between the number and the generation.
    while ((nI < nLen) && ((sString.at(nI) == QChar(' ')) || (sString.at(nI) == QChar('\t')) || (sString.at(nI) == QChar('\r')) || (sString.at(nI) == QChar('\n')) ||
                           (sString.at(nI) == QChar('\f')))) {
        ++nI;
    }
    // Read the generation.
    qint64 nGen = 0;
    bool bDigit = false;
    while ((nI < nLen) && (sString.at(nI) >= QChar('0')) && (sString.at(nI) <= QChar('9'))) {
        nGen = (nGen * 10) + (sString.at(nI).unicode() - '0');
        ++nI;
        bDigit = true;
    }

    return bDigit ? static_cast<qint32>(nGen) : 0;
}

XBinary::XVARIANT XPDF::_parseValue(const QString &sValue)
{
    XVARIANT varValue;

    bool bOk = false;
    const qlonglong ll = sValue.toLongLong(&bOk);  // use the ok flag: literal "0" is a valid integer, not a fallthrough

    if (bOk) {
        varValue.varType = XBinary::VT_INT64;
        varValue.var = ll;
    } else if (_isDateTime(sValue)) {
        varValue.varType = XBinary::VT_DATETIME;
        varValue.var = _getDateTime(sValue);
    } else if (_isString(sValue)) {
        varValue.varType = XBinary::VT_STRING;
        varValue.var = _getString(sValue);
    } else if (_isHex(sValue)) {
        varValue.varType = XBinary::VT_HEX;
        varValue.var = _getHex(sValue);
    } else if ((sValue == QLatin1String("true")) || (sValue == QLatin1String("false"))) {
        varValue.varType = XBinary::VT_VALUE;
        varValue.var = sValue;
    } else {
        bool bIsReal = false;
        const double dValue = sValue.toDouble(&bIsReal);
        if (bIsReal) {
            varValue.varType = XBinary::VT_DOUBLE;
            varValue.var = dValue;
        } else {
            varValue.varType = XBinary::VT_VALUE;
            varValue.var = sValue;
        }
    }

    return varValue;
}

XBinary::XVARIANT XPDF::getFirstStringValueByKey(QList<QString> *pListStrings, const QString &sKey, PDSTRUCT *pPdStruct)
{
    XBinary::XVARIANT varResult;

    const qint32 nNumberOfParts = pListStrings->count();

    for (qint32 j = 0; (j + 1 < nNumberOfParts) && XBinary::isPdStructNotCanceled(pPdStruct); ++j) {
        const QString &sCurrentKey = pListStrings->at(j);

        if (sCurrentKey == sKey) {
            XVARIANT varValue = _parseValue(pListStrings->at(j + 1));

            if (!varValue.var.isNull()) {
                varResult = varValue;
            }
        }
    }

    return varResult;
}

QStringList XPDF::_resolveFilterList(const QList<QString> *pListParts, const QString &sKey, PDSTRUCT *pPdStruct)
{
    QStringList listResult;

    const qint32 nCount = pListParts->count();

    for (qint32 i = 0; (i + 1 < nCount) && XBinary::isPdStructNotCanceled(pPdStruct); ++i) {
        if (pListParts->at(i) == sKey) {
            const QString &sNext = pListParts->at(i + 1);

            if (sNext == QLatin1String("[")) {
                for (qint32 q = i + 2; q < nCount; ++q) {
                    const QString &sTok = pListParts->at(q);
                    if (sTok == QLatin1String("]")) {
                        break;
                    }
                    if (sTok.startsWith(QLatin1Char('/'))) {
                        listResult.append(sTok);
                    }
                }
            } else if (sNext.startsWith(QLatin1Char('/'))) {
                listResult.append(sNext);
            }

            break;  // the first /Filter entry wins
        }
    }

    return listResult;
}

QString XPDF::_resolveFilespecName(const QList<QString> *pListParts, PDSTRUCT *pPdStruct)
{
    Q_UNUSED(pPdStruct)

    // Only a genuine file specification (carrying an embedded-file /EF dict) has a name worth surfacing.
    if (!pListParts->contains(QLatin1String("/EF"))) {
        return QString();
    }

    QString sName;
    const qint32 nCount = pListParts->count();

    for (qint32 i = 0; (i + 1) < nCount; ++i) {
        const QString &sKey = pListParts->at(i);
        if ((sKey == QLatin1String("/UF")) || (sKey == QLatin1String("/F"))) {
            const QString &sVal = pListParts->at(i + 1);
            if (_isString(sVal)) {  // the plain-string form is the file name; the /EF /F is an indirect ref, not a string
                const QString sCandidate = _getString(sVal);
                if (!sCandidate.isEmpty()) {
                    sName = sCandidate;
                    if (sKey == QLatin1String("/UF")) {
                        break;  // prefer the Unicode name
                    }
                }
            }
        }
    }

    return sName;
}

qint32 XPDF::_resolveEmbeddedRefId(const QList<QString> *pListParts, PDSTRUCT *pPdStruct)
{
    Q_UNUSED(pPdStruct)

    const qint32 nCount = pListParts->count();
    const qint32 nEfPos = pListParts->indexOf(QLatin1String("/EF"));
    if (nEfPos == -1) {
        return -1;
    }

    for (qint32 i = nEfPos + 1; (i + 1) < nCount; ++i) {
        const QString &sKey = pListParts->at(i);
        if ((sKey == QLatin1String("/F")) || (sKey == QLatin1String("/UF")) || (sKey == QLatin1String("/DOS")) || (sKey == QLatin1String("/Mac")) ||
            (sKey == QLatin1String("/Unix"))) {
            const QString &sVal = pListParts->at(i + 1);
            if (_isIndirectRef(sVal)) {
                return static_cast<qint32>(sVal.section(QChar(' '), 0, 0).toLongLong());
            }
        }
        if (sKey == QLatin1String(">>")) {
            break;  // end of the /EF dictionary
        }
    }

    return -1;
}

QList<XPDF::XPART> XPDF::getParts(qint32 nPartLimit, PDSTRUCT *pPdStruct)
{
    QList<XPART> listResult;

    PDSTRUCT pdStructEmpty = XBinary::createPdStruct();
    if (!pPdStruct) {
        pPdStruct = &pdStructEmpty;
    }
    const PDSTRUCTLIFETIME progressLifetime = retainPdStructLifetime(pPdStruct);
    QPointer<XPDF> guard(this);
    bool bProgressOwnerAlive = progressLifetime.isValid();
    if (!bProgressOwnerAlive) return listResult;

    const quint64 generation = getDeviceGeneration();
    const quint64 readFailures = getReadFailureGeneration();
    if (m_partsGeneration != generation) {
        m_partsGeneration = generation;
        m_partsCache.clear();
        m_partsCacheCosts.clear();
        m_partsCacheBytes = 0;
    }
    QPointer<QIODevice> device(getDevice());
    QFileDevice *file = qobject_cast<QFileDevice *>(device.data());
    const qint64 size = device ? device->size() : -1;
    const QFileInfo fileInfo(file ? file->fileName() : QString());
    const QDateTime modified = fileInfo.lastModified();
    const bool cacheable = file && fileInfo.isFile() && modified.isValid() && file->error() == QFileDevice::NoError && size >= 0 && pPdStruct->sErrorString.isEmpty();
    const QString fileName = file ? file->fileName() : QString();
    if (m_partsFileSize != size || m_partsModified != modified || m_partsFileName != fileName) {
        m_partsCache.clear();
        m_partsCacheCosts.clear();
        m_partsCacheBytes = 0;
        m_partsFileSize = size;
        m_partsModified = modified;
        m_partsFileName = fileName;
    }
    if (cacheable && XBinary::isPdStructNotCanceled(pPdStruct) && m_partsCache.contains(nPartLimit))
        return m_partsCache.value(nPartLimit);

    scanStructure(pPdStruct);
    bProgressOwnerAlive = isPdStructLifetimeAlive(progressLifetime);
    if (!guard || !bProgressOwnerAlive) return {};

    const qint32 nNumberOfObjects = m_listObjectsCache.count();

    if (nNumberOfObjects) {
        const qint32 _nFreeIndex = XBinary::getFreeIndex(pPdStruct);
        XBinary::setPdStructInit(pPdStruct, _nFreeIndex, nNumberOfObjects);

        for (qint32 i = 0; bProgressOwnerAlive && (i < nNumberOfObjects) && XBinary::isPdStructNotCanceled(pPdStruct); ++i) {
            const OBJECT &record = m_listObjectsCache.at(i);

            // Dict-only: getParts consumers read listParts via getValuesByKey; stream bodies are not needed,
            // so skip the expensive per-stream /Length resolution entirely.
            XPART xpart = handleXpart(record.nOffset, record.nID, nPartLimit, pPdStruct, false, &m_mapObjIdOffset);
            bProgressOwnerAlive = isPdStructLifetimeAlive(progressLifetime);
            if (!guard || !bProgressOwnerAlive) return {};

            listResult.append(xpart);

            bProgressOwnerAlive = XBinary::setPdStructCurrentIncrementChecked(pPdStruct, _nFreeIndex, progressLifetime);
            if (!guard || !bProgressOwnerAlive) return {};
        }

        if (bProgressOwnerAlive) {
            XBinary::setPdStructFinished(pPdStruct, _nFreeIndex);
        }
    }

    // getParts reads dictionaries from the cached object list without decoding object streams.
    // A read failure during this pass prevents caching the result.
    if (guard && cacheable && cacheSafeStructure() && getReadFailureGeneration() == readFailures &&
        device && getDevice() == device && getDeviceGeneration() == generation && device->size() == size &&
        QFileInfo(file->fileName()).lastModified() == modified && file->error() == QFileDevice::NoError && pPdStruct->sErrorString.isEmpty() && XBinary::isPdStructNotCanceled(pPdStruct) &&
        listResult.size() == nNumberOfObjects && m_partsCache.size() < 4) {
        const qint64 budget = 64LL * 1024 * 1024;
        qint64 bytes = 0;
        for (const XPART &part : listResult) {
            bytes += 128;
            if (bytes > budget) break;
            for (const QString &token : part.listParts) {
                bytes += token.size() * 2LL + 64;
                if (bytes > budget) break;
            }
            if (bytes > budget) break;
        }
        // Repeated metadata queries use larger token limits. Evict lower limits first.
        auto it = m_partsCache.begin();
        while (bytes <= budget && bytes > budget - m_partsCacheBytes && it != m_partsCache.end() && it.key() < nPartLimit) {
            const qint32 key = it.key();
            it = m_partsCache.erase(it);
            m_partsCacheBytes -= m_partsCacheCosts.take(key);
        }
        if (bytes <= budget - m_partsCacheBytes) {
            m_partsCache.insert(nPartLimit, listResult);
            m_partsCacheCosts.insert(nPartLimit, bytes);
            m_partsCacheBytes += bytes;
        }
    }
    return listResult;
}

QList<XBinary::XVARIANT> XPDF::getValuesByKey(QList<XPART> *pListObjects, const QString &sKey, PDSTRUCT *pPdStruct)
{
    QList<XVARIANT> listResult;
    QSet<QString> stVars;

    PDSTRUCT pdStructEmpty = XBinary::createPdStruct();
    if (!pPdStruct) {
        pPdStruct = &pdStructEmpty;
    }
    const PDSTRUCTLIFETIME progressLifetime = retainPdStructLifetime(pPdStruct);
    bool bProgressOwnerAlive = progressLifetime.isValid();
    if (!pListObjects || !bProgressOwnerAlive) return listResult;

    qint32 nNumberOfRecords = pListObjects->count();

    const qint32 _nFreeIndex = XBinary::getFreeIndex(pPdStruct);
    XBinary::setPdStructInit(pPdStruct, _nFreeIndex, nNumberOfRecords);

    for (qint32 i = 0; bProgressOwnerAlive && (i < nNumberOfRecords) && XBinary::isPdStructNotCanceled(pPdStruct); ++i) {
        const XPART &record = pListObjects->at(i);

        qint32 nNumberOfParts = record.listParts.count();

        for (qint32 j = 0; (j + 1 < nNumberOfParts) && XBinary::isPdStructNotCanceled(pPdStruct); ++j) {
            const QString &sPart = record.listParts.at(j);

            if (sPart == sKey) {
                XVARIANT varValue = _parseValue(record.listParts.at(j + 1));

                if (!varValue.var.isNull()) {
                    const QString key = varValue.var.toString();
                    if (!stVars.contains(key)) {
                        listResult.append(varValue);
                        stVars.insert(key);
                    }
                }
            }
        }

        bProgressOwnerAlive = XBinary::setPdStructCurrentIncrementChecked(pPdStruct, _nFreeIndex, progressLifetime);
        if (!bProgressOwnerAlive) return {};
    }

    if (bProgressOwnerAlive) {
        XBinary::setPdStructFinished(pPdStruct, _nFreeIndex);
    }

    return listResult;
}

qint32 XPDF::getType()
{
    return TYPE_DOCUMENT;
}

QString XPDF::typeIdToString(qint32 nType)
{
    QString sResult = tr("Unknown");

    switch (nType) {
        case TYPE_UNKNOWN: sResult = tr("Unknown"); break;
        case TYPE_DOCUMENT: sResult = tr("Document"); break;
    }

    return sResult;
}

QString XPDF::getHeaderCommentAsHex(PDSTRUCT *pPdStruct)
{
    QString sResult;

    const qint64 nFileSize = getSize();
    qint64 nCurrentOffset = getHeaderOffset(pPdStruct);
    if (nCurrentOffset < 0) {
        nCurrentOffset = 0;
    }

    OS_STRING osString = _readPDFString(nCurrentOffset, 100, pPdStruct);
    nCurrentOffset += osString.nSize;

    if ((nCurrentOffset < nFileSize) && (read_uint8(nCurrentOffset) == '%')) {
        ++nCurrentOffset;

        const qint64 nMaxRead = qMin<qint64>(40, nFileSize - nCurrentOffset);
        QByteArray baData = read_array(nCurrentOffset, nMaxRead);

        qint32 nLen = 0;
        while (nLen < baData.size()) {
            quint8 nChar = static_cast<quint8>(baData.at(nLen));
            if (isPdfStringTerminator(nChar)) break;
            ++nLen;
        }

        sResult = baData.left(nLen).toHex();
    }

    return sResult;
}

QString XPDF::getFilters(PDSTRUCT *pPdStruct)
{
    PDSTRUCT pdStructEmpty = XBinary::createPdStruct();
    if (!pPdStruct) {
        pPdStruct = &pdStructEmpty;
    }
    const PDSTRUCTLIFETIME progressLifetime = retainPdStructLifetime(pPdStruct);
    if (!progressLifetime.isValid()) return {};

    QList<XPART> listParts = getParts(100, pPdStruct);
    if (!isPdStructLifetimeAlive(progressLifetime)) return {};

    // Resolve each object's /Filter (single name or array) into clean, de-duplicated filter names.
    QSet<QString> stFilters;

    const qint32 nCount = listParts.count();
    for (qint32 i = 0; (i < nCount) && XBinary::isPdStructNotCanceled(pPdStruct); ++i) {
        const QStringList listResolved = _resolveFilterList(&(listParts.at(i).listParts), QLatin1String("/Filter"), pPdStruct);
        for (qint32 f = 0; f < listResolved.count(); ++f) {
            stFilters.insert(listResolved.at(f));
        }
    }

    QStringList listFilterNames = stFilters.values();
    listFilterNames.sort();

    return listFilterNames.join(QLatin1String(", "));
}

QString XPDF::getInfo(PDSTRUCT *pPdStruct)
{
    QStringList listLines;

    PDSTRUCT pdStructEmpty = XBinary::createPdStruct();
    if (!pPdStruct) {
        pPdStruct = &pdStructEmpty;
    }
    const PDSTRUCTLIFETIME progressLifetime = retainPdStructLifetime(pPdStruct);
    if (!progressLifetime.isValid()) return {};

    // Parse the document once (dictionary tokens only; stream bodies are resolved lazily where needed).
    QList<XPART> listObjects = getParts(256, pPdStruct);
    if (!isPdStructLifetimeAlive(progressLifetime)) return {};

    // Filters actually used across the document.
    {
        QSet<QString> stFilters;
        const qint32 nCount = listObjects.count();
        for (qint32 i = 0; (i < nCount) && XBinary::isPdStructNotCanceled(pPdStruct); ++i) {
            const QStringList listFilters = _resolveFilterList(&(listObjects.at(i).listParts), QLatin1String("/Filter"), pPdStruct);
            for (qint32 f = 0; f < listFilters.count(); ++f) {
                stFilters.insert(listFilters.at(f));
            }
        }
        if (!stFilters.isEmpty()) {
            QStringList listFilterNames = stFilters.values();
            listFilterNames.sort();
            listLines << (tr("Filters") + ": " + listFilterNames.join(QLatin1String(", ")));
        }
    }

    // Encryption first: when the document is encrypted, the Info-dictionary strings are ciphertext, so
    // showing them as "metadata" is misleading noise -- suppress them and say so instead.
    const QString sEncryption = getEncryptionInfoString(&listObjects, pPdStruct);
    if (!isPdStructLifetimeAlive(progressLifetime)) return {};
    // Populate m_security (V/R/P and the derived key) before reading permissions/metadata below.
    if (!sEncryption.isEmpty()) setupDecryption(QByteArray(), pPdStruct);
    if (!isPdStructLifetimeAlive(progressLifetime)) return {};
    if (!sEncryption.isEmpty()) {
        listLines << (tr("Encrypted") + ": " + sEncryption);
        if (m_security.nR != 0) {
            listLines << (tr("Permissions") + ": " + XPDFCrypt::permissionsToString(m_security.nP));
        }
    }

    const QString sLinearized = getLinearizedInfoString(&listObjects, pPdStruct);
    if (!isPdStructLifetimeAlive(progressLifetime)) return {};
    if (!sLinearized.isEmpty()) {
        listLines << sLinearized;
    }

    const QString sSuspicious = getSuspiciousInfoString(&listObjects, pPdStruct);
    if (!isPdStructLifetimeAlive(progressLifetime)) return {};
    if (!sSuspicious.isEmpty()) {
        listLines << sSuspicious;
    }

    const QString sJavaScript = getJavaScriptInfoString(&listObjects, pPdStruct);
    if (!isPdStructLifetimeAlive(progressLifetime)) return {};
    if (!sJavaScript.isEmpty()) {
        listLines << sJavaScript;
    }

    // Flatten to a single line: getInfo() feeds the DIE detection tag / FILEFORMATINFO::sInfo, where an
    // embedded newline would break the "PDF(ver)[...]" rendering.
    QString sResult = listLines.join(QLatin1String("; "));
    sResult.replace(QLatin1Char('\n'), QLatin1String("; "));
    return sResult;
}

QString XPDF::getJavaScriptInfoString(QList<XPART> *pListObjects, PDSTRUCT *pPdStruct)
{
#ifdef USE_PDFJSEMUL
    // Enable decryption (empty user password) so encrypted /JS is recovered before emulation.
    setupDecryption(QByteArray(), pPdStruct);

    QStringList listScripts;

    const qint32 nCount = pListObjects->count();
    for (qint32 i = 0; (i < nCount) && XBinary::isPdStructNotCanceled(pPdStruct); ++i) {
        const XPART &part = pListObjects->at(i);
        const qint32 nParts = part.listParts.count();

        for (qint32 j = 0; (j + 1) < nParts; ++j) {
            if (part.listParts.at(j) != QLatin1String("/JS")) {
                continue;
            }

            const QString &sVal = part.listParts.at(j + 1);
            QString sJs;

            if (isEncryptedButLocked()) {
                continue;  // encrypted document we could not unlock: never emit ciphertext as "JavaScript"
            }

            if (_isIndirectRef(sVal)) {
                // /JS points at an indirect object whose stream holds the script.
                const quint64 nId = static_cast<quint64>(sVal.section(QChar(' '), 0, 0).toLongLong());
                const qint64 nOffset = resolveObjectOffset(nId, &m_mapObjIdOffset, part.nOffset, pPdStruct);
                if (nOffset != -1) {
                    XPART jsPart = handleXpart(nOffset, static_cast<qint32>(nId), -1, pPdStruct, true, &m_mapObjIdOffset);
                    if (!jsPart.listStreams.isEmpty()) {
                        const STREAM &stream = jsPart.listStreams.at(0);
                        const qint64 nFileSize = getSize();
                        if ((stream.nOffset >= 0) && (stream.nOffset <= nFileSize) && (stream.nSize > 0) && (stream.nSize <= PDF_DEFAULT_DECODE_OUTPUT_LIMIT) &&
                            (stream.nSize <= (nFileSize - stream.nOffset))) {
                            QByteArray baRaw = read_array(stream.nOffset, stream.nSize);
                            if (m_bDecryptReady && m_security.bStreamsEncrypted) {
                                baRaw = decryptContent(baRaw, nId, jsPart.nGen);  // stream encrypted with its own id+gen
                            }
                            const QStringList listFilters = _resolveFilterList(&(jsPart.listParts), QLatin1String("/Filter"), pPdStruct);
                            QByteArray baDecoded;
                            // Apply the full filter chain so cascaded (e.g. ASCII85+Flate) scripts decode.
                            if (listFilters.isEmpty() || !decompressPdfChain(baRaw, listFilters, &baDecoded, pPdStruct)) {
                                baDecoded = baRaw;
                            }
                            sJs = QString::fromLatin1(baDecoded);
                        }
                    }
                }
            } else if (m_bDecryptReady) {
                // Encrypted inline /JS string: read EXACT ciphertext from the object and decrypt with its id.
                const QByteArray baObj = read_array(part.nOffset, qMin<qint64>(1048576, getSize() - part.nOffset));
                const QByteArray baRaw = rawStringValueInBuffer(baObj, "/JS");
                if (!baRaw.isEmpty()) {
                    // Inline strings follow /StrF (not /StmF); decrypt only when strings are encrypted.
                    sJs = m_security.bStringsEncrypted ? QString::fromLatin1(decryptContent(baRaw, part.nID, part.nGen)) : QString::fromLatin1(baRaw);
                }
            } else if (_isString(sVal)) {
                sJs = _getString(sVal);
            } else if (_isHex(sVal)) {
                sJs = QString::fromLatin1(QByteArray::fromHex(_getHex(sVal).toLatin1()));
            }

            if (!sJs.trimmed().isEmpty() && !listScripts.contains(sJs)) {
                listScripts.append(sJs);
            }
        }
    }

    // JavaScript is frequently packed inside a compressed object stream (/ObjStm). Decompress those and
    // pull inline /JS strings out of the decoded bytes so ObjStm-hidden scripts are emulated too.
    for (qint32 i = 0; (i < nCount) && XBinary::isPdStructNotCanceled(pPdStruct); ++i) {
        const XPART &part = pListObjects->at(i);
        if (!part.listParts.contains(QLatin1String("/ObjStm"))) {
            continue;
        }
        if (isEncryptedButLocked()) {
            continue;  // cannot decrypt: do not scan ciphertext for JS
        }

        XPART full = handleXpart(part.nOffset, part.nID, -1, pPdStruct, true, &m_mapObjIdOffset);
        if (full.listStreams.isEmpty()) {
            continue;
        }

        const STREAM &stream = full.listStreams.at(0);
        const qint64 nFileSize = getSize();
        if ((stream.nOffset < 0) || (stream.nOffset > nFileSize) || (stream.nSize <= 0) || (stream.nSize > PDF_DEFAULT_DECODE_OUTPUT_LIMIT) ||
            (stream.nSize > (nFileSize - stream.nOffset))) {
            continue;
        }

        QByteArray baRaw = read_array(stream.nOffset, stream.nSize);
        if (m_bDecryptReady && m_security.bStreamsEncrypted) {
            baRaw = decryptContent(baRaw, part.nID, full.nGen);  // ObjStm stream encrypted with the container id+gen
        }
        const QStringList listFilters = _resolveFilterList(&(full.listParts), QLatin1String("/Filter"), pPdStruct);
        QByteArray baDecoded;
        if (listFilters.isEmpty() || !decompressPdfChain(baRaw, listFilters, &baDecoded, pPdStruct)) {
            baDecoded = baRaw;
        }

        const QStringList listInner = extractJSStringsFromBuffer(baDecoded);
        for (qint32 k = 0; k < listInner.count(); ++k) {
            if (!listScripts.contains(listInner.at(k))) {
                listScripts.append(listInner.at(k));
            }
        }
    }

    if (listScripts.isEmpty()) {
        return QString();
    }

    QStringList listOut;
    XJSEmul emul;

    for (qint32 i = 0; (i < listScripts.count()) && XBinary::isPdStructNotCanceled(pPdStruct); ++i) {
        const XJS::XJSReport report = emul.analyze(listScripts.at(i));

        for (qint32 k = 0; k < report.indicators.count(); ++k) {
            listOut << (tr("JavaScript") + ": " + report.indicators.at(k));
        }
        for (qint32 k = 0; k < report.evalArguments.count(); ++k) {
            QString sPayload = report.evalArguments.at(k);
            if (sPayload.length() > 200) {
                sPayload = sPayload.left(200) + QStringLiteral(" ...");
            }
            listOut << (tr("JavaScript payload") + ": " + sPayload);
        }
        for (qint32 k = 0; k < report.apiCalls.count(); ++k) {
            listOut << (tr("JavaScript API") + ": " + report.apiCalls.at(k));
        }
    }

    return listOut.join(QLatin1Char('\n'));
#else
    Q_UNUSED(pListObjects)
    Q_UNUSED(pPdStruct)
    return QString();
#endif
}

QString XPDF::getMetaInfoString(QList<XPART> *pListObjects, PDSTRUCT *pPdStruct)
{
    static const char *const sKeys[] = {"/Title", "/Author", "/Subject", "/Keywords", "/Creator", "/Producer", "/CreationDate", "/ModDate"};
    const qint32 nKeys = static_cast<qint32>(sizeof(sKeys) / sizeof(sKeys[0]));

    QStringList listLines;

    PDSTRUCT pdStructEmpty = XBinary::createPdStruct();
    if (!pPdStruct) {
        pPdStruct = &pdStructEmpty;
    }
    const PDSTRUCTLIFETIME progressLifetime = retainPdStructLifetime(pPdStruct);
    if (!progressLifetime.isValid()) return {};

    for (qint32 k = 0; (k < nKeys) && XBinary::isPdStructNotCanceled(pPdStruct); ++k) {
        const QString sKey = QString::fromLatin1(sKeys[k]);
        const QList<XVARIANT> listValues = getValuesByKey(pListObjects, sKey, pPdStruct);
        if (!isPdStructLifetimeAlive(progressLifetime)) return {};

        for (qint32 v = 0; v < listValues.count(); ++v) {
            const QString sValue = listValues.at(v).var.toString();
            if (!sValue.isEmpty()) {
                listLines << (sKey.mid(1) + ": " + sValue);
                break;  // first non-empty value per key
            }
        }
    }

    return listLines.join(QLatin1Char('\n'));
}

namespace {
int trailerKeyIndex(const QList<QString> &parts, const QString &key);
}

QString XPDF::getEncryptionInfoString(QList<XPART> *pListObjects, PDSTRUCT *pPdStruct)
{
    QString sResult;

    // Describe the SAME authoritative /Encrypt dictionary that setupDecryption uses (trailer-referenced, newest
    // revision), so the descriptor never diverges from what is actually decrypted.
    const qint32 nEncIdx = findEncryptObjectIndex(pListObjects, pPdStruct);
    if (nEncIdx >= 0) {
        QList<QString> &listParts = (*pListObjects)[nEncIdx].listParts;

        qint32 nV = getFirstStringValueByKey(&listParts, QLatin1String("/V"), pPdStruct).var.toInt();
        const qint32 nR = getFirstStringValueByKey(&listParts, QLatin1String("/R"), pPdStruct).var.toInt();
        qint32 nLen = getFirstStringValueByKey(&listParts, QLatin1String("/Length"), pPdStruct).var.toInt();
        const XVARIANT vP = getFirstStringValueByKey(&listParts, QLatin1String("/P"), pPdStruct);
        const QString sStmF = getFirstStringValueByKey(&listParts, QLatin1String("/StmF"), pPdStruct).var.toString();
        QString sCFM = cryptFilterMethodByName(&listParts, sStmF);
        if (sCFM.isEmpty()) {
            sCFM = getFirstStringValueByKey(&listParts, QLatin1String("/CFM"), pPdStruct).var.toString();
        }

        // /V can read 0 when its token falls past the binary /O//U strings; infer it from the revision.
        if (nV == 0) {
            if (nR >= 5) nV = 5;
            else if (nR == 4) nV = 4;
            else if (nR == 3) nV = 2;
            else if (nR == 2) nV = 1;
        }
        // The crypt-filter /Length is in BYTES (5=RC4-40, 16=AES-128, 32=AES-256); the top-level /Length is in
        // bits (40/128/256). Key byte-counts are always < 40 and bit-counts are always >= 40, so scale up only
        // strictly-small values -- this keeps a legitimate top-level "/Length 40" (RC4-40, R2) at 40, not 320.
        if ((nLen > 0) && (nLen < 40)) {
            nLen = nLen * 8;
        }

        if (sCFM.startsWith(QLatin1Char('/'))) {
            sCFM = sCFM.mid(1);
        }
        if (sCFM == QLatin1String("V2")) {
            sCFM = QStringLiteral("RC4");  // /V2 crypt-filter method == RC4
        }
        if (sCFM.isEmpty()) {
            if (nV >= 5) {
                sCFM = QStringLiteral("AESV3");
            } else if (nV == 4) {
                sCFM = QStringLiteral("AESV2/RC4");
            } else {
                sCFM = QStringLiteral("RC4");
            }
        }

        // Return just the descriptor ("Standard V4 R4 128-bit AESV2 P=..."); callers add any label.
        sResult = QString("Standard V%1 R%2").arg(nV).arg(nR);
        if (nLen > 0) {
            sResult += QString(" %1-bit").arg(nLen);
        }
        sResult += QLatin1Char(' ') + sCFM;
        if (!vP.var.isNull()) {
            const qint64 p = vP.var.toLongLong();
            sResult += QString(" P=%1").arg((p >= 0x80000000LL && p <= 0xffffffffLL) ? p - 0x100000000LL : p);
        }
    }

    return sResult;
}

namespace {
int trailerKeyIndex(const QList<QString> &parts, const QString &key)
{
    int dictionaries = 0, arrays = 0;
    for (int i = 0; i < parts.size(); ++i) {
        const QString &t = parts.at(i);
        if (t == QLatin1String("<<")) ++dictionaries;
        else if (t == QLatin1String(">>")) --dictionaries;
        else if (t == QLatin1String("[")) ++arrays;
        else if (t == QLatin1String("]")) --arrays;
        else if (dictionaries == 1 && arrays == 0 && t == key) return i;
        if (dictionaries < 0 || arrays < 0) return -1;
    }
    return -1;
}
}

QString XPDF::getEncryption(PDSTRUCT *pPdStruct)
{
    PDSTRUCT pdStructEmpty = XBinary::createPdStruct();
    if (!pPdStruct) {
        pPdStruct = &pdStructEmpty;
    }
    const PDSTRUCTLIFETIME progressLifetime = retainPdStructLifetime(pPdStruct);
    if (!progressLifetime.isValid()) return {};

    const quint64 generation = getDeviceGeneration();
    const quint64 readFailures = getReadFailureGeneration();
    QPointer<XPDF> guard(this);
    if (m_encryptionCacheGeneration != generation) {
        m_encryptionCacheGeneration = generation;
        m_encryptionCacheValid = false;
        m_encryptionCache.clear();
    }
    if (!isPdStructNotCanceled(pPdStruct)) return {};
    QPointer<QIODevice> encryptionDevice(getDevice());
    QFileDevice *encryptionFile = qobject_cast<QFileDevice *>(encryptionDevice.data());
    const qint64 encryptionSize = encryptionDevice ? encryptionDevice->size() : -1;
    const QFileInfo encryptionInfo(encryptionFile ? encryptionFile->fileName() : QString());
    const QDateTime encryptionModified = encryptionInfo.lastModified();
    const bool mayCache = encryptionFile && encryptionInfo.isFile() && encryptionModified.isValid() && encryptionSize >= 0 &&
                          encryptionFile->error() == QFileDevice::NoError && getPdStructErrorString(pPdStruct).isEmpty();
    if (m_encryptionCacheSize != encryptionSize || m_encryptionCacheModified != encryptionModified ||
        m_encryptionCacheFileName != (encryptionFile ? encryptionFile->fileName() : QString())) m_encryptionCacheValid = false;
    if (mayCache && m_encryptionCacheValid) return m_encryptionCache;
    QList<XPART> listObjects = getParts(256, pPdStruct);
    if (!guard || !isPdStructLifetimeAlive(progressLifetime)) return {};
    QString result = getEncryptionInfoString(&listObjects, pPdStruct);
    if (!guard || !isPdStructLifetimeAlive(progressLifetime)) return {};
    if (result.isEmpty()) {
        // Identify only the active trailer's referenced dictionary. The
        // validated /Prev walk resolves the live xref entry, not decoys.
        bool offsetOk = false;
        const qint64 encryptOffset = getDocumentInfoPrimary(QStringLiteral("@EncryptOffset"), pPdStruct).toLongLong(&offsetOk);
        if (!guard || !isPdStructLifetimeAlive(progressLifetime)) return {};
        if (offsetOk && encryptOffset >= 0) {
            const XPART part = handleXpart(encryptOffset, 0, 256, pPdStruct, false, &m_mapObjIdOffset);
            const int filter = trailerKeyIndex(part.listParts, QLatin1String("/Filter"));
            if (filter >= 0 && filter + 1 < part.listParts.size()) {
                const QString name = part.listParts.at(filter + 1);
                if (name.startsWith(QLatin1Char('/')) && name.size() > 1 && name != QLatin1String("/Standard")) result = name.mid(1);
            }
        }
    }
    bool completeNegative = cacheSafeStructure() && pdfHasOnlyClassicXrefs(m_listStartHrefs) && m_partsCache.contains(256);
    for (qint32 i = m_listStartHrefs.size() - 1; result.isEmpty() && i >= 0; --i) {
        // Xref streams use a separate decoder/reader; until it reports
        // completion to this object, leave negative results uncached.
        if (!m_listStartHrefs.at(i).bIsXref) completeNegative = false;
        const QList<QString> parts = getTrailerParts(m_listStartHrefs.at(i), pPdStruct);
        if (!guard || !isPdStructLifetimeAlive(progressLifetime)) return {};
        int depth = 0;
        bool opened = false, closed = false;
        for (const QString &part : parts) {
            if (part == QLatin1String("<<")) { ++depth; opened = true; }
            else if (part == QLatin1String(">>")) {
                if (depth <= 0) { completeNegative = false; break; }
                if (--depth == 0) { closed = true; break; }
            }
        }
        if (!opened || !closed) completeNegative = false;
        const int at = trailerKeyIndex(parts, QLatin1String("/Encrypt"));
        if (at >= 0) {
            result = (at + 1 < parts.size() && parts.at(at + 1) != QLatin1String("null")) ? QStringLiteral("Unknown security handler") : QString();
            break;
        }
    }
    if (guard && (!result.isEmpty() || completeNegative) && cacheSafeStructure() && pdfHasOnlyClassicXrefs(m_listStartHrefs) &&
        getReadFailureGeneration() == readFailures &&
        isPdStructLifetimeAlive(progressLifetime) && isPdStructNotCanceled(pPdStruct) && mayCache &&
        encryptionDevice && getDevice() == encryptionDevice && encryptionDevice->size() == encryptionSize &&
        QFileInfo(encryptionFile->fileName()).lastModified() == encryptionModified && encryptionFile->error() == QFileDevice::NoError &&
        getPdStructErrorString(pPdStruct).isEmpty() && getDeviceGeneration() == generation) {
        m_encryptionCache = result;
        m_encryptionCacheSize = encryptionSize;
        m_encryptionCacheModified = encryptionModified;
        m_encryptionCacheFileName = encryptionFile->fileName();
        m_encryptionCacheValid = true;
    }
    return result;
}

bool XPDF::isEncrypted()
{
    // Overrides XBinary::isEncrypted() so FILEFORMATINFO::bIsEncrypted -> getFileFormatInfoString("[Encrypted]")
    // lights up across Formats, SpecAbstract (format record) and the DiE PDF signature automatically.
    return !getEncryption(nullptr).isEmpty();
}

QByteArray XPDF::_getRawBytesByKey(const QList<QString> *pListParts, const QString &sKey)
{
    const qint32 nCount = pListParts->count();
    for (qint32 i = 0; (i + 1) < nCount; ++i) {
        if (pListParts->at(i) == sKey) {
            const QString &sVal = pListParts->at(i + 1);
            if (_isString(sVal)) {
                return _getString(sVal).toLatin1();  // () literal content: bytes preserved as Latin1
            }
            if (_isHex(sVal)) {
                return QByteArray::fromHex(_getHex(sVal).toLatin1());
            }
            return QByteArray();
        }
    }
    return QByteArray();
}

QByteArray XPDF::findTrailerID(PDSTRUCT *pPdStruct)
{
    // /ID lives in the trailer dict: << ... /ID [ <hex1> <hex2> ] ... >>. Raw-scan for it (it is not an
    // enumerated object in classic-xref files). Returns the first ID element's bytes.
    const qint64 nFileSize = getSize();
    qint64 nFrom = 0;

    while (nFrom < nFileSize) {
        const qint64 nIdPos = find_ansiString(nFrom, nFileSize - nFrom, "/ID", pPdStruct);
        if (nIdPos == -1) {
            break;
        }

        const qint64 nChunk = qMin<qint64>(512, nFileSize - nIdPos);
        const QByteArray baChunk = read_array(nIdPos, nChunk);

        // Reject a longer name like "/IDTree": /ID must be followed by whitespace or '['.
        bool bBoundary = true;
        if (baChunk.size() > 3) {
            const char c = baChunk.at(3);
            bBoundary = (c == ' ') || (c == '\t') || (c == '\r') || (c == '\n') || (c == '[') || (c == '<');
        }

        if (bBoundary) {
            const qint32 nBr = baChunk.indexOf('[', 3);
            if (nBr != -1) {
                const qint32 nLt = baChunk.indexOf('<', nBr);
                if ((nLt != -1) && ((nLt + 1) < baChunk.size()) && (baChunk.at(nLt + 1) != '<')) {
                    const qint32 nGt = baChunk.indexOf('>', nLt);
                    if (nGt != -1) {
                        const QByteArray baID = QByteArray::fromHex(baChunk.mid(nLt + 1, nGt - nLt - 1).trimmed());
                        if (!baID.isEmpty()) {
                            return baID;
                        }
                    }
                }
            }
        }

        nFrom = nIdPos + 3;
    }

    return QByteArray();
}

QList<QString> XPDF::getTrailerParts(const STARTHREF &entry, PDSTRUCT *pPdStruct)
{
    QList<QString> parts;
    if (entry.bIsObject) return handleXpart(entry.nXrefOffset, 0, 512, pPdStruct, false, &m_mapObjIdOffset).listParts;
    if (!entry.bIsXref || entry.nFooterOffset <= entry.nXrefOffset || entry.nFooterOffset - entry.nXrefOffset > 16 * 1024 * 1024) return parts;
    QByteArray section = read_array(entry.nXrefOffset, entry.nFooterOffset - entry.nXrefOffset);
    qint64 trailerAt = section.indexOf("trailer");
    if (trailerAt < 0) return parts;
    qint64 offset = entry.nXrefOffset + trailerAt + 7;
    int depth = 0;
    while (offset < entry.nFooterOffset && isPdfWhitespaceByte(read_uint8(offset))) ++offset;
    for (int j = 0; j < 512 && offset < entry.nFooterOffset; ++j) {
        OS_STRING token = _readPDFStringPart(offset, pPdStruct);
        if (token.nSize <= 0 || token.sString.isEmpty()) break;
        offset += token.nSize;
        parts.append(token.sString);
        if (token.sString == QLatin1String("<<")) ++depth;
        else if (token.sString == QLatin1String(">>") && --depth == 0) break;
    }
    return parts;
}

qint64 XPDF::findTrailerEncryptId(PDSTRUCT *pPdStruct)
{
    scanStructure(pPdStruct);
    for (qint32 i = m_listStartHrefs.size() - 1; i >= 0; --i) {
        const QList<QString> parts = getTrailerParts(m_listStartHrefs.at(i), pPdStruct);
        const int at = trailerKeyIndex(parts, QLatin1String("/Encrypt"));
        if (at < 0) continue;
        if (at + 1 >= parts.size() || !_isIndirectRef(parts.at(at + 1))) return -1;
        bool ok = false;
        const qint64 id = parts.at(at + 1).simplified().section(QLatin1Char(' '), 0, 0).toLongLong(&ok);
        return ok && id > 0 ? id : -1;
    }
    return -1;
}

qint32 XPDF::findEncryptObjectIndex(QList<XPART> *pListObjects, PDSTRUCT *pPdStruct)
{
    bool offsetOk = false;
    const qint64 nAuthOffset = getDocumentInfoPrimary(QStringLiteral("@EncryptOffset"), pPdStruct).toLongLong(&offsetOk);
    if (!offsetOk || nAuthOffset < 0) return -1;
    qint32 nFallback = -1;
    const qint32 nCount = pListObjects->count();

    for (qint32 i = 0; (i < nCount) && XBinary::isPdStructNotCanceled(pPdStruct); ++i) {
        QList<QString> &listParts = (*pListObjects)[i].listParts;

        const qint32 nFilterPos = trailerKeyIndex(listParts, QLatin1String("/Filter"));
        if ((nFilterPos == -1) || ((nFilterPos + 1) >= listParts.count()) || (listParts.at(nFilterPos + 1) != QLatin1String("/Standard"))) {
            continue;
        }

        if (nFallback == -1) {
            nFallback = i;  // first "/Filter /Standard" object (legacy fallback)
        }

        if ((*pListObjects)[i].nOffset == nAuthOffset) return i;
    }

    Q_UNUSED(nFallback);
    return -1;
}

bool XPDF::setupDecryption(const QByteArray &baPassword, PDSTRUCT *pPdStruct)
{
    if (m_bDecryptReady) {
        return true;  // already unlocked
    }
    // The empty-password call also runs the common-password sweep; re-run only if a new non-empty password arrives.
    if (m_bDecryptChecked && baPassword.isEmpty()) {
        return false;
    }

    PDSTRUCT pdStructEmpty = XBinary::createPdStruct();
    if (!pPdStruct) {
        pPdStruct = &pdStructEmpty;
    }
    const PDSTRUCTLIFETIME progressLifetime = retainPdStructLifetime(pPdStruct);
    if (!progressLifetime.isValid()) return false;

    m_bDecryptChecked = true;
    m_bDecryptReady = false;

    QList<XPART> listObjects = getParts(256, pPdStruct);
    if (!isPdStructLifetimeAlive(progressLifetime)) {
        m_bDecryptChecked = false;
        return false;
    }

    // Select the authoritative Standard /Encrypt dictionary via the trailer /Encrypt reference (newest revision),
    // not merely the first "/Filter /Standard" object -- an incremental update or a decoy can leave a stale one.
    const qint32 nEncIdx = findEncryptObjectIndex(&listObjects, pPdStruct);
    if (!isPdStructLifetimeAlive(progressLifetime)) {
        m_bDecryptChecked = false;
        return false;
    }
    if (nEncIdx >= 0) {
        QList<QString> &listParts = listObjects[nEncIdx].listParts;

        XPDFCrypt::SECURITY security;
        security.nV = getFirstStringValueByKey(&listParts, QLatin1String("/V"), pPdStruct).var.toInt();
        security.nR = getFirstStringValueByKey(&listParts, QLatin1String("/R"), pPdStruct).var.toInt();
        security.nP = getFirstStringValueByKey(&listParts, QLatin1String("/P"), pPdStruct).var.toLongLong();

        // /O /U /OE /UE are binary (nulls/octal escapes): read the object's raw bytes and parse EXACTLY.
        const qint64 nEncOffset = listObjects[nEncIdx].nOffset;
        const QByteArray baEncObj = read_array(nEncOffset, qMin<qint64>(8192, getSize() - nEncOffset));
        security.baO = rawStringValueInBuffer(baEncObj, "/O");
        security.baU = rawStringValueInBuffer(baEncObj, "/U");
        security.baOE = rawStringValueInBuffer(baEncObj, "/OE");
        security.baUE = rawStringValueInBuffer(baEncObj, "/UE");

        // Crypt-filter dispatch (/V>=4). /StmF//StrF name the stream/string crypt filters; a value of /Identity
        // means that class is left in the clear. Resolve the STREAM filter's /CFM scoped to its own sub-dict so a
        // multi-filter /Encrypt dict doesn't pick the wrong method. For /V<4 there are no crypt filters (RC4,
        // everything encrypted) -- /StmF//StrF are absent, so the flags default to encrypted.
        const QString sStmF = getFirstStringValueByKey(&listParts, QLatin1String("/StmF"), pPdStruct).var.toString();
        const QString sStrF = getFirstStringValueByKey(&listParts, QLatin1String("/StrF"), pPdStruct).var.toString();
        security.bStreamsEncrypted = (sStmF != QLatin1String("/Identity"));
        security.bStringsEncrypted = (sStrF != QLatin1String("/Identity"));

        QString sCFM = cryptFilterMethodByName(&listParts, sStmF);
        if (sCFM.isEmpty()) {
            sCFM = getFirstStringValueByKey(&listParts, QLatin1String("/CFM"), pPdStruct).var.toString();
        }
        security.bAES = sCFM.contains(QLatin1String("AES"));

        const QString sEncMeta = getFirstStringValueByKey(&listParts, QLatin1String("/EncryptMetadata"), pPdStruct).var.toString();
        security.bEncryptMetadata = (sEncMeta != QLatin1String("false"));

        const qint32 nLen = getFirstStringValueByKey(&listParts, QLatin1String("/Length"), pPdStruct).var.toInt();
        if (security.nR >= 5) {
            security.nKeyBytes = 32;
        } else if (nLen >= 40) {
            security.nKeyBytes = nLen / 8;  // /Length in bits (40/128)
        } else if (nLen > 0) {
            security.nKeyBytes = nLen;  // crypt-filter /Length already in bytes (5/16)
        } else {
            security.nKeyBytes = 5;  // ISO 32000: default /Length is 40 bits (5 bytes) for every revision
        }

        // /V may be absent (some writers omit it for R5/R6); infer it so decryptObject picks the AES-256 path.
        if ((security.nR >= 5) && (security.nV < 5)) {
            security.nV = 5;
        }
        // Classify AES-256 AFTER the /V inference so a /V-omitted R6 file is still recognised.
        security.bAES256 = (security.nV >= 5) || (security.nR >= 5) || (sCFM == QLatin1String("/AESV3"));

        security.baID = findTrailerID(pPdStruct);
        if (!isPdStructLifetimeAlive(progressLifetime)) {
            m_bDecryptChecked = false;
            return false;
        }
        m_security = security;

        // Build the candidate list. An EXPLICIT password is tried on its own (user then owner) -- we must not
        // mask a wrong explicit password by auto-cracking. The DEFAULT (empty) triage call additionally sweeps a
        // short list of common weak passwords so trivially-protected files still open unattended.
        QList<QByteArray> listPasswords;
        listPasswords.append(baPassword);
        if (baPassword.isEmpty()) {
            static const char *g_szCommon[] = {"123456", "1234",  "12345", "123456789", "password", "0000",   "1111",
                                               "111111", "admin", "user",  "owner",     "abc123",   "letmein"};
            for (qint32 nC = 0; nC < static_cast<qint32>(sizeof(g_szCommon) / sizeof(g_szCommon[0])); ++nC) {
                const QByteArray baCandidate(g_szCommon[nC]);
                if (!listPasswords.contains(baCandidate)) {
                    listPasswords.append(baCandidate);
                }
            }
        }

        const qint32 nPwCount = listPasswords.count();
        for (qint32 nPw = 0; (nPw < nPwCount) && XBinary::isPdStructNotCanceled(pPdStruct); ++nPw) {
            bool bPasswordOk = false;
            bool bIsOwner = false;
            QByteArray baKey = XPDFCrypt::tryPassword(security, listPasswords.at(nPw), &bPasswordOk, &bIsOwner);
            if (bPasswordOk && !baKey.isEmpty()) {
                m_baFileKey = baKey;
                m_bDecryptOwner = bIsOwner;
                m_baDecryptPassword = listPasswords.at(nPw);
                m_bDecryptReady = true;
                break;
            }
        }
    }

    return m_bDecryptReady;
}

QString XPDF::getPermissions(PDSTRUCT *pPdStruct)
{
    if (!isEncrypted()) {
        return QString();
    }
    setupDecryption(QByteArray(), pPdStruct);
    if (m_security.nR == 0) {
        return QString();  // security block not parsed (not the Standard handler)
    }
    return XPDFCrypt::permissionsToString(m_security.nP);
}

bool XPDF::isDecryptable() const
{
    return m_bDecryptReady;
}

bool XPDF::isEncryptedButLocked() const
{
    // m_security.nR is set by setupDecryption once the /Encrypt dict is parsed; m_bDecryptReady means a password
    // (empty/common/owner) unlocked it. Encrypted-but-not-ready => callers must not treat ciphertext as plaintext.
    return (m_security.nR != 0) && (!m_bDecryptReady);
}

QByteArray XPDF::decryptContent(const QByteArray &baData, quint64 nObjNum, quint32 nGeneration)
{
    if (!m_bDecryptReady) {
        return baData;
    }
    return XPDFCrypt::decryptObject(baData, nObjNum, nGeneration, m_security, m_baFileKey);
}

namespace {
QString decodePdfTextBytes(const QByteArray &baData)
{
    if ((baData.size() >= 2) && (static_cast<quint8>(baData.at(0)) == 0xFE) && (static_cast<quint8>(baData.at(1)) == 0xFF)) {
        QString sResult;
        for (qint32 i = 2; (i + 1) < baData.size(); i += 2) {
            sResult.append(QChar((static_cast<quint8>(baData.at(i)) << 8) | static_cast<quint8>(baData.at(i + 1))));
        }
        return sResult;
    }
    return QString::fromLatin1(baData);
}
}  // namespace

namespace {
QString decodeDocumentInfoBytes(const QByteArray &raw)
{
    static const quint16 docEncoding[256] = {0x0000,0x0001,0x0002,0x0003,0x0004,0x0005,0x0006,0x0007,0x0008,0x0009,0x000a,0x000b,0x000c,0x000d,0x000e,0x000f,0x0010,0x0011,0x0012,0x0013,0x0014,0x0015,0x0000,0x0017,0x02d8,0x02c7,0x02c6,0x02d9,0x02dd,0x02db,0x02da,0x02dc,0x0020,0x0021,0x0022,0x0023,0x0024,0x0025,0x0026,0x0027,0x0028,0x0029,0x002a,0x002b,0x002c,0x002d,0x002e,0x002f,0x0030,0x0031,0x0032,0x0033,0x0034,0x0035,0x0036,0x0037,0x0038,0x0039,0x003a,0x003b,0x003c,0x003d,0x003e,0x003f,0x0040,0x0041,0x0042,0x0043,0x0044,0x0045,0x0046,0x0047,0x0048,0x0049,0x004a,0x004b,0x004c,0x004d,0x004e,0x004f,0x0050,0x0051,0x0052,0x0053,0x0054,0x0055,0x0056,0x0057,0x0058,0x0059,0x005a,0x005b,0x005c,0x005d,0x005e,0x005f,0x0060,0x0061,0x0062,0x0063,0x0064,0x0065,0x0066,0x0067,0x0068,0x0069,0x006a,0x006b,0x006c,0x006d,0x006e,0x006f,0x0070,0x0071,0x0072,0x0073,0x0074,0x0075,0x0076,0x0077,0x0078,0x0079,0x007a,0x007b,0x007c,0x007d,0x007e,0x0000,0x2022,0x2020,0x2021,0x2026,0x2014,0x2013,0x0192,0x2044,0x2039,0x203a,0x2212,0x2030,0x201e,0x201c,0x201d,0x2018,0x2019,0x201a,0x2122,0xfb01,0xfb02,0x0141,0x0152,0x0160,0x0178,0x017d,0x0131,0x0142,0x0153,0x0161,0x017e,0x0000,0x20ac,0x00a1,0x00a2,0x00a3,0x00a4,0x00a5,0x00a6,0x00a7,0x00a8,0x00a9,0x00aa,0x00ab,0x00ac,0x0000,0x00ae,0x00af,0x00b0,0x00b1,0x00b2,0x00b3,0x00b4,0x00b5,0x00b6,0x00b7,0x00b8,0x00b9,0x00ba,0x00bb,0x00bc,0x00bd,0x00be,0x00bf,0x00c0,0x00c1,0x00c2,0x00c3,0x00c4,0x00c5,0x00c6,0x00c7,0x00c8,0x00c9,0x00ca,0x00cb,0x00cc,0x00cd,0x00ce,0x00cf,0x00d0,0x00d1,0x00d2,0x00d3,0x00d4,0x00d5,0x00d6,0x00d7,0x00d8,0x00d9,0x00da,0x00db,0x00dc,0x00dd,0x00de,0x00df,0x00e0,0x00e1,0x00e2,0x00e3,0x00e4,0x00e5,0x00e6,0x00e7,0x00e8,0x00e9,0x00ea,0x00eb,0x00ec,0x00ed,0x00ee,0x00ef,0x00f0,0x00f1,0x00f2,0x00f3,0x00f4,0x00f5,0x00f6,0x00f7,0x00f8,0x00f9,0x00fa,0x00fb,0x00fc,0x00fd,0x00fe,0x00ff};
    if (raw.size() > 65536) return {};
    if (raw.startsWith("\xFE\xFF") || raw.startsWith("\xFF\xFE")) {
        if ((raw.size() - 2) & 1) return {};
        bool little = static_cast<quint8>(raw[0]) == 0xff;
        QString value;
        for (int i = 2; i < raw.size(); i += 2) {
            quint16 u = little ? (quint8(raw[i]) | (quint16(quint8(raw[i+1])) << 8)) : ((quint16(quint8(raw[i])) << 8) | quint8(raw[i+1]));
            if (!u) return {};
            if (u >= 0xd800 && u <= 0xdbff) {
                if (i + 3 >= raw.size()) return {};
                quint16 lo = little ? (quint8(raw[i+2]) | (quint16(quint8(raw[i+3])) << 8)) : ((quint16(quint8(raw[i+2])) << 8) | quint8(raw[i+3]));
                if (lo < 0xdc00 || lo > 0xdfff) return {};
                value.append(QChar(u)); value.append(QChar(lo)); i += 2;
            } else if (u >= 0xdc00 && u <= 0xdfff) return {};
            else value.append(QChar(u));
        }
        return value;
    }
    if (raw.startsWith("\xEF\xBB\xBF")) {
        const QByteArray bytes = raw.mid(3);
        QString value = QString::fromUtf8(bytes.constData(), bytes.size());
        if (value.toUtf8() != bytes || value.contains(QChar(0))) return {};
        return value;
    }
    QString value;
    for (char c : raw) { quint16 u = docEncoding[quint8(c)]; if (!u) return {}; value.append(QChar(u)); }
    return value;
}
QString decodeDocumentInfoToken(const QByteArray &token)
{
    if (token.isEmpty()) return {};
    if (token.at(0) == '<') {
        QByteArray hex;
        bool closed = false;
        for (int i = 1; i < token.size(); ++i) {
            const char c = token.at(i);
            if (c == '>') { closed = true; break; }
            if (isPdfWhitespaceByte(quint8(c))) continue;
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return {};
            hex.append(c);
        }
        if (!closed) return {};
        if (hex.size() & 1) hex.append('0');
        return decodeDocumentInfoBytes(QByteArray::fromHex(hex));
    }
    if (token.at(0) != '(') return {};
    return decodeDocumentInfoBytes(parsePdfStringExact(token, 0));
}
}

QString XPDF::getDocumentInfoPrimary(const QString &key, PDSTRUCT *pPdStruct)
{
    const quint64 readFailures = getReadFailureGeneration();
    static const QStringList keys = {QStringLiteral("Title"), QStringLiteral("Author"), QStringLiteral("Subject"), QStringLiteral("Keywords"),
                                     QStringLiteral("Creator"), QStringLiteral("Producer"), QStringLiteral("CreationDate"), QStringLiteral("ModDate")};
    const bool rootQuery = key == QLatin1String("@XmpRoot");
    const bool offsetQuery = key.startsWith(QLatin1String("@XmpOffset:"));
    const bool encryptQuery = key == QLatin1String("@EncryptOffset");
    if (!keys.contains(key) && !rootQuery && !offsetQuery && !encryptQuery) return QString();
    scanStructure(pPdStruct);
    if (m_listStartHrefs.isEmpty()) return QString();
    QList<QString> trailer;
    QList<STARTHREF> chain;
    QSet<qint64> visited;
    bool encryptedDocument = false;
    STARTHREF current = m_listStartHrefs.last();
    for (int i = 0; i < 128; ++i) {
        if (visited.contains(current.nXrefOffset)) return QString();
        visited.insert(current.nXrefOffset);
        chain.append(current);
        const QList<QString> parts = getTrailerParts(current, pPdStruct);
        if (parts.isEmpty()) return QString();
        if (rootQuery || offsetQuery) {
            int dict = 0, array = 0, encryptCount = 0;
            for (const QString &token : parts) {
                if (token == QLatin1String("<<")) ++dict;
                else if (token == QLatin1String(">>")) --dict;
                else if (token == QLatin1String("[")) ++array;
                else if (token == QLatin1String("]")) --array;
                else if (dict == 1 && array == 0 && token == QLatin1String("/Encrypt")) ++encryptCount;
                if (dict < 0 || array < 0) return QString();
            }
            if (dict != 0 || array != 0 || encryptCount > 1) return QString();
        }
        if (!encryptQuery && trailerKeyIndex(parts, QLatin1String("/Encrypt")) >= 0) {
            encryptedDocument = true;
            // Only the catalog and its XMP stream may be read without a key.
            // Prove the active encryption dictionary is Standard security and
            // explicitly leaves metadata clear; Info strings remain encrypted.
            if (!rootQuery && !offsetQuery) return QString();
            bool validOffset = false;
            const qint64 encOffset = getDocumentInfoPrimary(QStringLiteral("@EncryptOffset"), pPdStruct).toLongLong(&validOffset);
            if (!validOffset || encOffset < 0) return QString();
            const XPART enc = handleXpart(encOffset, 0, 256, pPdStruct, false, &m_mapObjIdOffset);
            auto uniqueTopLevel = [&](const QString &key) {
                int dict = 0, array = 0, count = 0;
                for (const QString &token : enc.listParts) {
                    if (token == QLatin1String("<<")) ++dict;
                    else if (token == QLatin1String(">>")) --dict;
                    else if (token == QLatin1String("[")) ++array;
                    else if (token == QLatin1String("]")) --array;
                    else if (dict == 1 && array == 0 && token == key) ++count;
                    if (dict < 0 || array < 0) return false;
                }
                return dict == 0 && array == 0 && count == 1;
            };
            const int filter = trailerKeyIndex(enc.listParts, QLatin1String("/Filter"));
            const int metadata = trailerKeyIndex(enc.listParts, QLatin1String("/EncryptMetadata"));
            const int version = trailerKeyIndex(enc.listParts, QLatin1String("/V"));
            const int revision = trailerKeyIndex(enc.listParts, QLatin1String("/R"));
            const int stmFilter = trailerKeyIndex(enc.listParts, QLatin1String("/StmF"));
            const int subFilter = trailerKeyIndex(enc.listParts, QLatin1String("/SubFilter"));
            bool okVersion = false, okRevision = false;
            const int v = version >= 0 && version + 1 < enc.listParts.size() ? enc.listParts.at(version + 1).toInt(&okVersion) : 0;
            const int r = revision >= 0 && revision + 1 < enc.listParts.size() ? enc.listParts.at(revision + 1).toInt(&okRevision) : 0;
            const bool standard = filter >= 0 && filter + 1 < enc.listParts.size() && enc.listParts.at(filter + 1) == QLatin1String("/Standard") &&
                okVersion && okRevision && ((v == 4 && r == 4) || (v == 5 && (r == 5 || r == 6))) && uniqueTopLevel(QStringLiteral("/R"));
            const bool pubSec = filter >= 0 && filter + 1 < enc.listParts.size() && enc.listParts.at(filter + 1) == QLatin1String("/Adobe.PubSec") &&
                okVersion && v == 4 && subFilter >= 0 && subFilter + 1 < enc.listParts.size() &&
                enc.listParts.at(subFilter + 1) == QLatin1String("/adbe.pkcs7.s5") && uniqueTopLevel(QStringLiteral("/SubFilter"));
            const bool clearMetadata = standard && metadata >= 0 && metadata + 1 < enc.listParts.size() &&
                enc.listParts.at(metadata + 1) == QLatin1String("false") && uniqueTopLevel(QStringLiteral("/EncryptMetadata"));
            const bool identity = (standard || pubSec) && stmFilter >= 0 && stmFilter + 1 < enc.listParts.size() &&
                enc.listParts.at(stmFilter + 1) == QLatin1String("/Identity") && uniqueTopLevel(QStringLiteral("/StmF"));
            Q_UNUSED(clearMetadata);
            Q_UNUSED(identity);
            if (!uniqueTopLevel(QStringLiteral("/Filter")) || !uniqueTopLevel(QStringLiteral("/V")) || (!standard && !pubSec) ||
                (metadata >= 0 && !uniqueTopLevel(QStringLiteral("/EncryptMetadata"))) ||
                (stmFilter >= 0 && !uniqueTopLevel(QStringLiteral("/StmF"))) ||
                (stmFilter >= 0 && (stmFilter + 1 >= enc.listParts.size() ||
                 !enc.listParts.at(stmFilter + 1).startsWith(QLatin1Char('/')))) ||
                (standard && metadata >= 0 && (metadata + 1 >= enc.listParts.size() ||
                 (enc.listParts.at(metadata + 1) != QLatin1String("false") && enc.listParts.at(metadata + 1) != QLatin1String("true"))))) return QString();
        }
        const QString trailerKey = encryptQuery ? QStringLiteral("/Encrypt") : rootQuery || offsetQuery ? QStringLiteral("/Root") : QStringLiteral("/Info");
        if (trailer.isEmpty() && trailerKeyIndex(parts, trailerKey) >= 0) trailer = parts;
        int prevAt = trailerKeyIndex(parts, QLatin1String("/Prev"));
        if (prevAt < 0) break;
        if (prevAt + 1 >= parts.size()) return QString();
        bool ok = false;
        qint64 prev = parts.at(prevAt + 1).toLongLong(&ok);
        if (!ok || prev < 0 || prev >= getSize()) return QString();
        bool found = false;
        for (const STARTHREF &entry : m_listStartHrefs) if (entry.nXrefOffset == prev) { current = entry; found = true; break; }
        if (!found) {
            OS_STRING head = _readPDFString(prev, 40, pPdStruct);
            qint64 footer = find_ansiString(prev, getSize() - prev, "startxref", pPdStruct);
            if (footer < 0 || (!_isXref(head.sString) && !_isObject(head.sString))) return QString();
            current = STARTHREF(); current.nXrefOffset = prev; current.nFooterOffset = footer;
            current.bIsXref = _isXref(head.sString); current.bIsObject = _isObject(head.sString);
        }
        if (i == 127) return QString();
    }
    if (trailer.isEmpty()) return QString();
    int idx = trailerKeyIndex(trailer, encryptQuery ? QStringLiteral("/Encrypt") : rootQuery || offsetQuery ? QStringLiteral("/Root") : QStringLiteral("/Info"));
    if (idx < 0 || idx + 1 >= trailer.size()) return QString();
    const QString ref = offsetQuery ? key.mid(11) : trailer.at(idx + 1);
    if (!_isIndirectRef(ref)) return QString();
    bool okId = false, okGen = false;
    const QStringList fields = ref.simplified().split(QLatin1Char(' '));
    if (fields.size() != 3 || fields.at(2) != QLatin1String("R")) return QString();
    const quint64 id = fields.at(0).toULongLong(&okId);
    const quint32 gen = fields.at(1).toUInt(&okGen);
    if (!okId || !okGen || !id) return QString();
    // The authoritative xref chain below supplies the needed object; parsing
    // all physical objects here produced no data used by this lookup.
    if (!XBinary::isPdStructNotCanceled(pPdStruct)) return QString();
    // Resolve each object from newest to oldest /Prev section; explicit free
    // entries stop the search and therefore cannot revive stale metadata.
    auto resolveEntry = [&](quint64 target, qint64 *offset, QPair<quint64, quint64> *compressed) -> int {
        for (const STARTHREF &entry : chain) {
            if (entry.bIsObject) {
                bool valid = false;
                getObjectsFromXrefStream(entry.nXrefOffset, &valid, pPdStruct, 8 * 1024 * 1024);
                if (!valid) return 3;
                if (m_mapLatestDirect.contains(target)) {
                    if ((encryptQuery || offsetQuery) && target == id && m_mapLatestDirectGeneration.value(target, std::numeric_limits<quint64>::max()) != gen) return 3;
                    *offset = m_mapLatestDirect.value(target);
                    return *offset < 0 ? 3 : 1;
                }
                if (m_mapLatestCompressed.contains(target)) { *compressed = m_mapLatestCompressed.value(target); return 2; }
            } else if (entry.bIsXref) {
                qint64 pos = entry.nXrefOffset;
                OS_STRING xref = _readPDFString(pos, 20, pPdStruct);
                if (!_isXref(xref.sString) || xref.nSize <= 0) return 3;
                pos += xref.nSize;
                for (int section = 0; section < 100000 && pos < entry.nFooterOffset; ++section) {
                    OS_STRING line = _readPDFString(pos, 64, pPdStruct);
                    if (line.nSize <= 0) return 3;
                    pos += line.nSize;
                    const QStringList words = line.sString.simplified().split(QLatin1Char(' '));
                    if (words.size() != 2) break;
                    bool okFirst = false, okCount = false;
                    quint64 first = words.at(0).toULongLong(&okFirst), count = words.at(1).toULongLong(&okCount);
                    if (!okFirst || !okCount || count > 1000000 || first > std::numeric_limits<quint64>::max() - count) return 3;
                    for (quint64 j = 0; j < count; ++j) {
                        OS_STRING row = _readPDFString(pos, 64, pPdStruct);
                        if (row.nSize <= 0) return 3;
                        pos += row.nSize;
                        if (target != first + j) continue;
                        const QStringList values = row.sString.simplified().split(QLatin1Char(' '));
                        if (values.size() != 3 || values.at(2) == QLatin1String("f")) return 3;
                        bool ok = false;
                        const qint64 value = values.at(0).toLongLong(&ok);
                        if (!ok || value <= 0 || value >= getSize() || values.at(2) != QLatin1String("n")) return 3;
                        if ((encryptQuery || offsetQuery) && target == id) {
                            bool validGeneration = false;
                            const quint32 entryGeneration = values.at(1).toUInt(&validGeneration);
                            if (!validGeneration || entryGeneration != gen) return 3;
                        }
                        *offset = value;
                        return 1;
                    }
                }
            }
        }
        return 0;
    };
    qint64 authoritative = -1;
    QPair<quint64, quint64> location;
    const int kind = resolveEntry(id, &authoritative, &location);
    if (kind == 0 || kind == 3 || (kind == 2 && gen != 0)) return QString();
    if (encryptedDocument && kind == 2) return QString(); // Object streams are encrypted, even if XMP is clear.
    if (offsetQuery) {
        if (kind != 1) return QString();
        const OS_STRING header = _readPDFStringPart_title(authoritative, 40, pPdStruct);
        if (!_isObject(header.sString) || static_cast<quint64>(getObjectID(header.sString)) != id ||
            static_cast<quint32>(getObjectGen(header.sString)) != gen) return QString();
        return QString::number(authoritative);
    }
    if (encryptQuery) {
        if (kind != 1) return QString();
        const OS_STRING header = _readPDFStringPart_title(authoritative, 40, pPdStruct);
        if (!_isObject(header.sString) || static_cast<quint64>(getObjectID(header.sString)) != id ||
            static_cast<quint32>(getObjectGen(header.sString)) != gen) return QString();
        return QString::number(authoritative);
    }
    if (kind == 2) {
        qint64 streamOffset = -1;
        QPair<quint64, quint64> unused;
        if (resolveEntry(location.first, &streamOffset, &unused) != 1) return QString();
        XPART streamPart = handleXpart(streamOffset, location.first, 512, pPdStruct, true, &m_mapObjIdOffset);
        if (streamPart.nID != location.first || streamPart.nGen != 0 || !streamPart.listParts.contains(QLatin1String("/ObjStm")) || streamPart.listStreams.size() != 1) return QString();
        const qint64 count = getFirstStringValueByKey(&streamPart.listParts, QLatin1String("/N"), pPdStruct).var.toLongLong();
        const qint64 first = getFirstStringValueByKey(&streamPart.listParts, QLatin1String("/First"), pPdStruct).var.toLongLong();
        const STREAM &stream = streamPart.listStreams.first();
        const qint64 limit = 8 * 1024 * 1024;
        if (count <= 0 || count > 100000 || location.second >= quint64(count) || first < 0 || first > limit || stream.nOffset < 0 ||
            stream.nSize <= 0 || stream.nSize > limit || stream.nOffset > getSize() - stream.nSize) return QString();
        const QByteArray packed = read_array(stream.nOffset, stream.nSize);
        QStringList filters = _resolveFilterList(&streamPart.listParts, QLatin1String("/Filter"), pPdStruct);
        QByteArray decoded;
        if (filters.isEmpty()) decoded = packed;
        else if (filters.size() == 1 && (filters.first() == QLatin1String("/FlateDecode") || filters.first() == QLatin1String("/Fl"))) {
            if (!decompressPdfChain(packed, filters, &decoded, pPdStruct, limit)) return QString();
        } else return QString();
        if (decoded.size() > limit || first > decoded.size()) return QString();
        const QList<QByteArray> header = decoded.left(int(first)).simplified().split(' ');
        if (header.size() != count * 2) return QString();
        bool okObject = false, okOffset = false;
        const quint64 objectId = header.at(int(location.second * 2)).toULongLong(&okObject);
        const qint64 objectOffset = header.at(int(location.second * 2 + 1)).toLongLong(&okOffset);
        if (!okObject || !okOffset || objectId != id || objectOffset < 0 || objectOffset >= decoded.size() - first) return QString();
        qint64 objectEnd = decoded.size();
        if (location.second + 1 < quint64(count)) {
            bool okNext = false;
            const qint64 next = header.at(int(location.second * 2 + 3)).toLongLong(&okNext);
            if (!okNext || next <= objectOffset || next > decoded.size() - first) return QString();
            objectEnd = first + next;
        }
        QBuffer buffer(&decoded);
        if (!buffer.open(QIODevice::ReadOnly)) return QString();
        XPDF inner(&buffer);
        qint64 pos = first + objectOffset;
        int depth = 0, arrays = 0;
        QString catalogRef; bool catalogType = false;
        const QString pdfKey = rootQuery ? QStringLiteral("/Metadata") : QLatin1Char('/') + key;
        for (int j = 0; j < 512 && pos < objectEnd; ++j) {
            while (pos < objectEnd && isPdfWhitespaceByte(quint8(decoded.at(int(pos))))) ++pos;
            if (pos >= objectEnd) return QString();
            OS_STRING token = inner._readPDFStringPart(pos, pPdStruct);
            if (token.nSize <= 0 || token.nSize > objectEnd - pos || token.sString.isEmpty()) return QString();
            pos += token.nSize;
            if (token.sString == QLatin1String("<<")) { ++depth; continue; }
            if (token.sString == QLatin1String(">>")) { if (--depth == 0) break; continue; }
            if (token.sString == QLatin1String("[")) { ++arrays; continue; }
            if (token.sString == QLatin1String("]")) { --arrays; continue; }
            if (depth != 1 || arrays != 0) continue;
            if (rootQuery && token.sString == QLatin1String("/Type")) {
                OS_STRING value = inner._readPDFStringPart(pos, pPdStruct);
                catalogType = value.sString == QLatin1String("/Catalog");
            }
            if (token.sString != pdfKey) continue;
            OS_STRING value = inner._readPDFStringPart(pos, pPdStruct);
            if (rootQuery) { if (_isIndirectRef(value.sString)) catalogRef = value.sString; continue; }
            if (value.nSize <= 0 || value.nSize > 65536 || value.nSize > objectEnd - pos || (!_isString(value.sString) && !_isHex(value.sString))) return QString();
            return decodeDocumentInfoToken(decoded.mid(int(pos), int(value.nSize)));
        }
        return rootQuery && catalogType ? catalogRef : QString();
    }
    {
        if (authoritative < 0) return QString();
        const XPART part = handleXpart(authoritative, id, 512, pPdStruct, false, &m_mapObjIdOffset);
        if (part.nID != id || part.nGen != gen) return QString();
        const QString pdfKey = rootQuery ? QStringLiteral("/Metadata") : QLatin1Char('/') + key;
        qint64 pos = part.nOffset;
        OS_STRING header = _readPDFStringPart_title(pos, 20, pPdStruct);
        if (header.nSize <= 0 || !_isObject(header.sString)) return QString();
        pos += header.nSize;
        const qint64 dictionaryStart = pos;
        int depth = 0, arrays = 0;
        QString catalogRef; bool catalogType = false;
        for (int j = 0; j < 512 && pos < getSize(); ++j) {
            OS_STRING token = _readPDFStringPart(pos, pPdStruct);
            if (token.nSize <= 0 || token.sString.isEmpty()) return QString();
            pos += token.nSize;
            if (token.sString == QLatin1String("<<")) { ++depth; continue; }
            if (token.sString == QLatin1String(">>")) { if (--depth == 0) break; continue; }
            if (token.sString == QLatin1String("[")) { ++arrays; continue; }
            if (token.sString == QLatin1String("]")) { --arrays; continue; }
            if (depth != 1 || arrays != 0) continue;
            if (rootQuery && token.sString == QLatin1String("/Type")) {
                OS_STRING value = _readPDFStringPart(pos, pPdStruct);
                catalogType = value.sString == QLatin1String("/Catalog");
            }
            if (token.sString != pdfKey) continue;
            const qint64 valuePos = pos;
            OS_STRING value = _readPDFStringPart(pos, pPdStruct);
            if (rootQuery) { if (_isIndirectRef(value.sString)) catalogRef = value.sString; continue; }
            if (value.nSize <= 0 || value.nSize > 65536 || (!_isString(value.sString) && !_isHex(value.sString))) return QString();
            const QByteArray original = read_array(valuePos, value.nSize);
            const QString result = decodeDocumentInfoToken(original);
            /* A completed direct Info dictionary can supply the other keys
             * without resolving its xref chain again. The first occurrence of
             * each key is authoritative, even if its value is unusable. */
            QFileDevice *infoFile = qobject_cast<QFileDevice *>(getDevice());
            const QFileInfo infoBefore(infoFile ? infoFile->fileName() : QString());
            const qint64 infoSize = infoFile ? infoFile->size() : -1;
            const QDateTime infoModified = infoBefore.lastModified();
            QPointer<XPDF> infoOwner(this);
            QPointer<QFileDevice> infoGuard(infoFile);
            const PDSTRUCTLIFETIME infoLifetime = retainPdStructLifetime(pPdStruct);
            if (!rootQuery && !offsetQuery && !result.isEmpty() && infoFile && infoBefore.isFile() && infoModified.isValid() &&
                (!pPdStruct || isPdStructLifetimeAlive(infoLifetime)) && infoFile->error() == QFileDevice::NoError &&
                XBinary::isPdStructNotCanceled(pPdStruct)) {
                const quint64 generation = getDeviceGeneration();
                qint64 cursor = dictionaryStart;
                int dictDepth = 0, arrayDepth = 0;
                bool complete = false, valid = true;
                QSet<QString> seen;
                QMap<QString, QString> collected;
                for (int k = 0; k < 512 && infoOwner && infoGuard && (!pPdStruct || isPdStructLifetimeAlive(infoLifetime)) &&
                                    cursor < getSize() && XBinary::isPdStructNotCanceled(pPdStruct); ++k) {
                    OS_STRING tok = _readPDFStringPart(cursor, pPdStruct);
                    if (!infoOwner || !infoGuard || (pPdStruct && !isPdStructLifetimeAlive(infoLifetime))) return result;
                    if (tok.nSize <= 0 || tok.sString.isEmpty()) { valid = false; break; }
                    cursor += tok.nSize;
                    if (tok.sString == QLatin1String("<<")) { ++dictDepth; continue; }
                    if (tok.sString == QLatin1String(">>")) { if (--dictDepth == 0) { complete = true; break; } continue; }
                    if (tok.sString == QLatin1String("[")) { ++arrayDepth; continue; }
                    if (tok.sString == QLatin1String("]")) { --arrayDepth; continue; }
                    if (dictDepth != 1 || arrayDepth != 0 || !tok.sString.startsWith(QLatin1Char('/'))) continue;
                    const QString field = tok.sString.mid(1);
                    if (!keys.contains(field) || seen.contains(field)) continue;
                    seen.insert(field);
                    OS_STRING candidate = _readPDFStringPart(cursor, pPdStruct);
                    if (!infoOwner || !infoGuard || (pPdStruct && !isPdStructLifetimeAlive(infoLifetime))) return result;
                    if (candidate.nSize <= 0 || candidate.nSize > 65536 || (!_isString(candidate.sString) && !_isHex(candidate.sString))) continue;
                    const QByteArray raw = read_array(cursor, candidate.nSize);
                    if (!infoOwner || !infoGuard || (pPdStruct && !isPdStructLifetimeAlive(infoLifetime))) return result;
                    if (raw.size() != candidate.nSize) { valid = false; break; }
                    const QString text = decodeDocumentInfoToken(raw);
                    if (!text.isEmpty()) collected.insert(field, text);
                }
                if (infoOwner && infoGuard && (!pPdStruct || isPdStructLifetimeAlive(infoLifetime)) &&
                    complete && valid && cacheSafeStructure() && pdfHasOnlyClassicXrefs(m_listStartHrefs) && getReadFailureGeneration() == readFailures &&
                    generation == getDeviceGeneration() && getDevice() == infoFile && infoFile->size() == infoSize &&
                    QFileInfo(infoFile->fileName()).lastModified() == infoModified && infoFile->error() == QFileDevice::NoError &&
                    XBinary::isPdStructNotCanceled(pPdStruct)) {
                    for (auto it = collected.cbegin(); it != collected.cend(); ++it) m_documentInfoPositive.insert(it.key(), it.value());
                    for (const QString &field : keys) {
                        if (!collected.contains(field)) m_documentInfoPrimaryAbsent.insert(field);
                    }
                }
            }
            return result;
        }
        if (rootQuery && catalogType) return catalogRef;
    }
    return QString();
}

QMap<QString, QString> XPDF::getXmpDocumentInfo(PDSTRUCT *pPdStruct)
{
    QMap<QString, QString> result;
    const QString ref = getDocumentInfoPrimary(QStringLiteral("@XmpRoot"), pPdStruct);
    const QStringList fields = ref.simplified().split(QLatin1Char(' '));
    if (fields.size() != 3 || fields.at(2) != QLatin1String("R")) return result;
    bool okId = false, okGen = false, okOffset = false;
    const quint64 id = fields.at(0).toULongLong(&okId);
    const quint32 gen = fields.at(1).toUInt(&okGen);
    const qint64 offset = getDocumentInfoPrimary(QStringLiteral("@XmpOffset:") + ref, pPdStruct).toLongLong(&okOffset);
    if (!okId || !okGen || !okOffset || !id || offset < 0) return result;
    XPART part = handleXpart(offset, id, 512, pPdStruct, true, &m_mapObjIdOffset);
    const int typePos = trailerKeyIndex(part.listParts, QStringLiteral("/Type"));
    const int subtypePos = trailerKeyIndex(part.listParts, QStringLiteral("/Subtype"));
    if (part.nID != id || part.nGen != gen || part.listStreams.size() != 1 || typePos < 0 || subtypePos < 0 ||
        typePos + 1 >= part.listParts.size() || subtypePos + 1 >= part.listParts.size() ||
        part.listParts.at(typePos + 1) != QLatin1String("/Metadata") || part.listParts.at(subtypePos + 1) != QLatin1String("/XML")) return result;
    const STREAM &stream = part.listStreams.first();
    const qint64 limit = 4 * 1024 * 1024;
    if (stream.nOffset < 0 || stream.nSize <= 0 || stream.nSize > limit || stream.nOffset > getSize() - stream.nSize) return result;
    const QByteArray raw = read_array(stream.nOffset, stream.nSize);
    QStringList filters = _resolveFilterList(&part.listParts, QStringLiteral("/Filter"), pPdStruct);
    int directFilterCount = 0, filterDepth = 0, filterArray = 0;
    for (const QString &token : part.listParts) {
        if (token == QLatin1String("<<")) ++filterDepth; else if (token == QLatin1String(">>")) --filterDepth;
        else if (token == QLatin1String("[")) ++filterArray; else if (token == QLatin1String("]")) --filterArray;
        else if (filterDepth == 1 && filterArray == 0 && token == QLatin1String("/Filter")) ++directFilterCount;
    }
    const int directFilter = trailerKeyIndex(part.listParts, QStringLiteral("/Filter"));
    if (directFilter >= 0) {
        const QList<QString> directParts = part.listParts.mid(directFilter);
        filters = _resolveFilterList(&directParts, QStringLiteral("/Filter"), pPdStruct);
    }
    if (filterDepth || filterArray || directFilterCount > 1 ||
        (directFilterCount == 0 && !filters.isEmpty()) ||
        (directFilterCount == 1 && (directFilter < 0 || filters.isEmpty()))) return result;
    bool explicitIdentity = false;
    struct XmpPredictor { int predictor = 1; int columns = 1; int colors = 1; int bits = 8; int earlyChange = 1; };
    QList<XmpPredictor> xmpPredictors;
    if (filters.contains(QStringLiteral("/Crypt"))) {
        // Accept only a directly encoded first Crypt filter with an explicit
        // Identity parameter, followed by one Flate filter (if present).
        QList<QString> p = part.listParts;
        int di = trailerKeyIndex(p, QStringLiteral("/DecodeParms"));
        // Expand only parameter values, never PDF strings from encrypted objects.
        // Each reference must resolve to a direct, active xref entry; object
        // streams may themselves be encrypted even when XMP is clear.
        if (di >= 0 && di + 1 < p.size()) {
            QSet<QString> active;
            int referenceCount = 0;
            std::function<bool(const QList<QString> &, int &, QList<QString> &, int, bool)> expand;
            expand = [&](const QList<QString> &in, int &pos, QList<QString> &out, int depth, bool indirect) -> bool {
                if (depth > 32 || pos >= in.size() || out.size() >= 512 || !XBinary::isPdStructNotCanceled(pPdStruct)) return false;
                QString token = in.at(pos++);
                // The general tokenizer joins generation-zero references only.
                // Join nonzero generations locally without changing other scans.
                bool idOk = false, generationOk = false;
                token.toULongLong(&idOk);
                if (idOk && pos + 1 < in.size()) {
                    in.at(pos).toUInt(&generationOk);
                    if (generationOk && in.at(pos + 1) == QLatin1String("R")) {
                        token += QLatin1Char(' ') + in.at(pos) + QLatin1String(" R");
                        pos += 2;
                    }
                }
                if (_isIndirectRef(token)) {
                    const QString normalized = token.simplified();
                    if (++referenceCount > 64 || active.contains(normalized)) return false;
                    active.insert(normalized);
                    bool ok = false;
                    const qint64 objectOffset = getDocumentInfoPrimary(QStringLiteral("@XmpOffset:") + normalized, pPdStruct).toLongLong(&ok);
                    if (!ok || objectOffset < 0 || objectOffset >= getSize()) return false;
                    qint64 cursor = objectOffset;
                    const OS_STRING header = _readPDFStringPart_title(cursor, 40, pPdStruct);
                    if (header.nSize <= 0) return false;
                    cursor += header.nSize;
                    QList<QString> objectParts;
                    bool ended = false;
                    while (objectParts.size() < 512 && cursor < getSize() && cursor - objectOffset <= 65536 && XBinary::isPdStructNotCanceled(pPdStruct)) {
                        const OS_STRING item = _readPDFStringPart(cursor, pPdStruct);
                        if (item.nSize <= 0 || item.nSize > 65536 || cursor - objectOffset > 65536 - item.nSize) return false;
                        cursor += item.nSize;
                        if (item.sString == QLatin1String("endobj")) { ended = true; break; }
                        if (item.sString.isEmpty() || item.sString == QLatin1String("stream")) return false;
                        objectParts.append(item.sString);
                    }
                    if (!ended || objectParts.isEmpty()) return false;
                    int inner = 0;
                    const bool valid = expand(objectParts, inner, out, depth + 1, true) && inner == objectParts.size();
                    active.remove(normalized);
                    return valid;
                }
                if (indirect && (token.startsWith(QLatin1Char('(')) || (token.startsWith(QLatin1Char('<')) && token != QLatin1String("<<")))) return false;
                if (token == QLatin1String("[") || token == QLatin1String("<<")) {
                    const bool dictionary = token == QLatin1String("<<");
                    const QString end = dictionary ? QStringLiteral(">>") : QStringLiteral("]");
                    out.append(token);
                    while (pos < in.size() && in.at(pos) != end) {
                        if (dictionary) {
                            const QString key = in.at(pos++);
                            if (!key.startsWith(QLatin1Char('/')) || out.size() >= 512) return false;
                            out.append(key);
                        }
                        if (!expand(in, pos, out, depth + 1, indirect)) return false;
                    }
                    if (pos >= in.size() || out.size() >= 512) return false;
                    ++pos; out.append(end); return true;
                }
                if (token == QLatin1String("]") || token == QLatin1String(">>")) return false;
                out.append(token);
                return true;
            };
            int pos = di + 1;
            QList<QString> expanded;
            if (!expand(p, pos, expanded, 0, false)) return result;
            for (int i = pos - 1; i > di; --i) p.removeAt(i);
            for (int i = expanded.size() - 1; i >= 0; --i) p.insert(di + 1, expanded.at(i));
        }
        const int fi = trailerKeyIndex(p, QStringLiteral("/Filter"));
        di = trailerKeyIndex(p, QStringLiteral("/DecodeParms"));
        int filterCount = 0, parmsCount = 0, depth = 0, array = 0;
        for (const QString &t : p) {
            if (t == QLatin1String("<<")) ++depth; else if (t == QLatin1String(">>")) --depth;
            else if (t == QLatin1String("[")) ++array; else if (t == QLatin1String("]")) --array;
            else if (depth == 1 && array == 0) { if (t == QLatin1String("/Filter")) ++filterCount; if (t == QLatin1String("/DecodeParms")) ++parmsCount; }
        }
        const QStringList directParms = {QStringLiteral("<<"), QStringLiteral("/Name"), QStringLiteral("/Identity"), QStringLiteral(">>")};
        const QStringList directDefault = {QStringLiteral("<<"), QStringLiteral(">>")};
        const bool noParms = parmsCount == 0 && di < 0;
        bool arrayIdentity = false;
        if (fi >= 0 && fi + 2 < p.size() && p.at(fi + 1) == QLatin1String("[") && filters.size() >= 1 &&
            filters.size() <= 8 && filters.first() == QLatin1String("/Crypt")) {
            int pos = fi + 2;
            bool valid = true;
            for (const QString &filter : filters) {
                if (pos >= p.size() || p.at(pos++) != filter) { valid = false; break; }
            }
            valid = valid && pos < p.size() && p.at(pos) == QLatin1String("]");
            if (valid && !noParms) {
                if (parmsCount != 1 || di < 0 || di + 1 >= p.size()) valid = false;
                else if (p.at(di + 1) != QLatin1String("null")) {
                    int at = di + 1;
                    if (p.at(at++) != QLatin1String("[") || at >= p.size()) valid = false;
                    else if (p.at(at) == QLatin1String("null")) ++at;
                    else if (p.mid(at, directParms.size()) == directParms) at += directParms.size();
                    else if (p.mid(at, directDefault.size()) == directDefault) at += directDefault.size();
                    else valid = false;
                    for (int i = 1; valid && i < filters.size(); ++i) {
                        XmpPredictor pred;
                        if (at >= p.size()) { valid = false; break; }
                        if (p.at(at) == QLatin1String("null")) ++at;
                        else if (p.at(at++) == QLatin1String("<<")) {
                            QSet<QString> seen;
                            while (valid && at < p.size() && p.at(at) != QLatin1String(">>")) {
                                const QString key = p.at(at++);
                                if (!key.startsWith(QLatin1Char('/')) || seen.contains(key) || at >= p.size()) { valid = false; break; }
                                seen.insert(key);
                                if (key != QLatin1String("/Predictor") && key != QLatin1String("/Columns") && key != QLatin1String("/Colors") && key != QLatin1String("/BitsPerComponent") && key != QLatin1String("/EarlyChange")) {
                                    const QString value = p.at(at++);
                                    if (value == QLatin1String("<<") || value == QLatin1String("[") || value == QLatin1String(">>") || value == QLatin1String("]")) valid = false;
                                    continue;
                                }
                                bool ok = false; int value = p.at(at++).toInt(&ok);
                                if (!ok) { valid = false; break; }
                                if (key == QLatin1String("/Predictor")) pred.predictor = value;
                                else if (key == QLatin1String("/Columns")) pred.columns = value;
                                else if (key == QLatin1String("/Colors")) pred.colors = value;
                                else if (key == QLatin1String("/BitsPerComponent")) pred.bits = value;
                                else if (key == QLatin1String("/EarlyChange") && (filters.at(i) == QLatin1String("/LZWDecode") || filters.at(i) == QLatin1String("/LZW")) && (value == 0 || value == 1)) pred.earlyChange = value;
                                else { valid = false; break; }
                            }
                            if (!valid || at >= p.size() || p.at(at++) != QLatin1String(">>")) valid = false;
                            if (pred.predictor != 1 && filters.at(i) != QLatin1String("/FlateDecode") && filters.at(i) != QLatin1String("/Fl") && filters.at(i) != QLatin1String("/LZWDecode") && filters.at(i) != QLatin1String("/LZW")) valid = false;
                        } else valid = false;
                        xmpPredictors.append(pred);
                    }
                    if (valid && (at >= p.size() || p.at(at) != QLatin1String("]"))) valid = false;
                }
            }
            arrayIdentity = valid;
        }
        const bool directIdentity = fi >= 0 && fi + 1 < p.size() && p.at(fi + 1) == QLatin1String("/Crypt") &&
            (noParms || (parmsCount == 1 && di >= 0 && (p.mid(di + 1, directParms.size()) == directParms ||
             p.mid(di + 1, directDefault.size()) == directDefault || (di + 1 < p.size() && p.at(di + 1) == QLatin1String("null"))))) &&
            filters == QStringList({QStringLiteral("/Crypt")});
        if (depth != 0 || array != 0 || filterCount != 1 || parmsCount > 1 || fi < 0 ||
            (!arrayIdentity && !directIdentity)) return result;
        explicitIdentity = true;
        filters.removeFirst();
        for (QString &filter : filters) {
            if (filter == QLatin1String("/Fl")) filter = QStringLiteral("/FlateDecode");
            else if (filter == QLatin1String("/A85")) filter = QStringLiteral("/ASCII85Decode");
            else if (filter == QLatin1String("/AHx")) filter = QStringLiteral("/ASCIIHexDecode");
            else if (filter == QLatin1String("/RL")) filter = QStringLiteral("/RunLengthDecode");
            else if (filter == QLatin1String("/LZW")) filter = QStringLiteral("/LZWDecode");
        }
    }
    if (isEncrypted() && !explicitIdentity) {
        bool ok = false;
        const qint64 encOffset = getDocumentInfoPrimary(QStringLiteral("@EncryptOffset"), pPdStruct).toLongLong(&ok);
        if (!ok || encOffset < 0) return result;
        const XPART enc = handleXpart(encOffset, 0, 256, pPdStruct, false, &m_mapObjIdOffset);
        const int meta = trailerKeyIndex(enc.listParts, QStringLiteral("/EncryptMetadata"));
        const int stm = trailerKeyIndex(enc.listParts, QStringLiteral("/StmF"));
        int depth = 0, array = 0, metas = 0, stms = 0;
        for (const QString &t : enc.listParts) {
            if (t == QLatin1String("<<")) ++depth; else if (t == QLatin1String(">>")) --depth;
            else if (t == QLatin1String("[")) ++array; else if (t == QLatin1String("]")) --array;
            else if (depth == 1 && array == 0) { if (t == QLatin1String("/EncryptMetadata")) ++metas; if (t == QLatin1String("/StmF")) ++stms; }
        }
        const int filter = trailerKeyIndex(enc.listParts, QStringLiteral("/Filter"));
        const bool standard = filter >= 0 && filter + 1 < enc.listParts.size() && enc.listParts.at(filter + 1) == QLatin1String("/Standard");
        const bool metaClear = standard && metas == 1 && meta + 1 < enc.listParts.size() && enc.listParts.at(meta + 1) == QLatin1String("false");
        const bool streamClear = stms == 0 || (stms == 1 && stm + 1 < enc.listParts.size() && enc.listParts.at(stm + 1) == QLatin1String("/Identity"));
        bool publicMetadataClear = false;
        if (!standard && stms == 1 && stm + 1 < enc.listParts.size()) {
            const QList<QString> &parts = enc.listParts;
            const QString selected = parts.at(stm + 1);
            int cfCount = 0, cf = -1, dictDepth = 0, arrayDepth = 0;
            for (int i = 0; i < parts.size(); ++i) {
                const QString &t = parts.at(i);
                if (t == QLatin1String("<<")) ++dictDepth; else if (t == QLatin1String(">>")) --dictDepth;
                else if (t == QLatin1String("[")) ++arrayDepth; else if (t == QLatin1String("]")) --arrayDepth;
                else if (dictDepth == 1 && arrayDepth == 0 && t == QLatin1String("/CF")) { ++cfCount; cf = i; }
            }
            if (selected.startsWith(QLatin1Char('/')) && cfCount == 1 && cf + 1 < parts.size() && parts.at(cf + 1) == QLatin1String("<<")) {
                auto readDict = [&](int start, QMap<QString, int> *values) {
                    int i = start + 1;
                    while (i < parts.size() && parts.at(i) != QLatin1String(">>")) {
                        const QString key = parts.at(i++);
                        if (!key.startsWith(QLatin1Char('/')) || values->contains(key) || i >= parts.size()) return false;
                        values->insert(key, i);
                        const QString value = parts.at(i++);
                        if (value == QLatin1String("<<") || value == QLatin1String("[")) {
                            QList<QString> ends; ends.append(value == QLatin1String("<<") ? QStringLiteral(">>") : QStringLiteral("]"));
                            while (i < parts.size() && !ends.isEmpty()) {
                                const QString t = parts.at(i++);
                                if (t == QLatin1String("<<")) ends.append(QStringLiteral(">>"));
                                else if (t == QLatin1String("[")) ends.append(QStringLiteral("]"));
                                else if (t == QLatin1String(">>") || t == QLatin1String("]")) {
                                    if (ends.takeLast() != t) return false;
                                }
                            }
                            if (!ends.isEmpty()) return false;
                        } else if (value == QLatin1String(">>") || value == QLatin1String("]")) return false;
                    }
                    return i < parts.size() && parts.at(i) == QLatin1String(">>");
                };
                QMap<QString, int> cryptFilters;
                if (readDict(cf + 1, &cryptFilters) && cryptFilters.contains(selected)) {
                    const int selectedAt = cryptFilters.value(selected);
                    if (parts.at(selectedAt) == QLatin1String("<<")) {
                        QMap<QString, int> selectedValues;
                        if (readDict(selectedAt, &selectedValues) && selectedValues.contains(QStringLiteral("/EncryptMetadata")))
                            publicMetadataClear = parts.at(selectedValues.value(QStringLiteral("/EncryptMetadata"))) == QLatin1String("false");
                    }
                }
            }
        }
        if (depth || array || (!metaClear && !streamClear && !publicMetadataClear)) return result;
    }
    QByteArray xml;
    if (filters.isEmpty()) xml = raw;
    else {
        for (const QString &filter : filters) if (pdfFilterToHandleMethod(filter) == HANDLE_METHOD_STORE) return result;
        if (explicitIdentity && !xmpPredictors.isEmpty()) {
            if (xmpPredictors.size() != filters.size()) return result;
            xml = raw;
            for (int i = 0; i < filters.size(); ++i) {
                QByteArray next;
                const XmpPredictor &pred = xmpPredictors.at(i);
                if (!decompressPdfBuffer(xml, pdfFilterToHandleMethod(filters.at(i)), limit, &next, pPdStruct, pred.earlyChange)) return result;
                if (pred.predictor != 1) {
                    if ((pred.predictor != 2 && (pred.predictor < 10 || pred.predictor > 15)) || pred.columns <= 0 || pred.columns > 65536 || pred.colors <= 0 || pred.colors > 65536 || (pred.bits != 1 && pred.bits != 2 && pred.bits != 4 && pred.bits != 8 && pred.bits != 16)) return result;
                    const qint64 row = (qint64(pred.columns) * pred.colors * pred.bits + 7) / 8;
                    if (row <= 0 || row > limit || (pred.predictor == 2 ? next.size() % row : next.size() % (row + 1))) return result;
                    if (pred.predictor >= 10) for (qint64 offset = 0; offset < next.size(); offset += row + 1) if (static_cast<quint8>(next.at(int(offset))) > 4) return result;
                    if (pred.predictor == 2 && pred.bits != 8) {
                        const qint64 samples = qint64(pred.columns) * pred.colors;
                        const quint32 mask = (quint32(1) << pred.bits) - 1;
                        for (qint64 off = 0; off < next.size(); off += row) {
                            for (qint64 s = pred.colors; s < samples; ++s) {
                                if ((s & 4095) == 0 && !XBinary::isPdStructNotCanceled(pPdStruct)) return result;
                                const qint64 bit = s * pred.bits, prior = (s - pred.colors) * pred.bits;
                                auto get = [&](qint64 b) -> quint32 {
                                    quint32 value = 0;
                                    for (int j = 0; j < pred.bits; ++j) value = (value << 1) | ((quint8(next.at(int(off + (b+j)/8))) >> (7-(b+j)%8)) & 1);
                                    return value;
                                };
                                const quint32 value = (get(bit) + get(prior)) & mask;
                                for (int j = 0; j < pred.bits; ++j) {
                                    const qint64 b = bit+j; const int idx = int(off+b/8), shift = 7-int(b%8);
                                    quint8 byte = quint8(next.at(idx)); byte = quint8((byte & ~(1U << shift)) | (((value >> (pred.bits-1-j)) & 1U) << shift)); next[idx] = char(byte);
                                }
                            }
                        }
                    } else if (!_applyPredictor(&next, pred.predictor, pred.columns, pred.colors, pred.bits)) return result;
                }
                xml = next;
            }
        } else if (!decompressPdfChain(raw, filters, &xml, pPdStruct, limit)) return result;
    }
    if (xml.size() > limit) return result;
    const QString dc = QStringLiteral("http://purl.org/dc/elements/1.1/");
    const QString pdf = QStringLiteral("http://ns.adobe.com/pdf/1.3/");
    const QString xmp = QStringLiteral("http://ns.adobe.com/xap/1.0/");
    const QString pdfaId = QStringLiteral("http://www.aiim.org/pdfa/ns/id/");
    const QString pdfuaId = QStringLiteral("http://www.aiim.org/pdfua/ns/id/");
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    auto property = [&](const QStringView &ns, const QStringView &name) -> QString {
#else
    auto property = [&](const QStringRef &ns, const QStringRef &name) -> QString {
#endif
        if (ns == pdfaId) {
            if (name == QLatin1String("part")) return QStringLiteral("PDFApart");
            if (name == QLatin1String("conformance")) return QStringLiteral("PDFAconformance");
        } else if (ns == pdfuaId) {
            if (name == QLatin1String("part")) return QStringLiteral("PDFUApart");
        } else if (ns == dc) {
            if (name == QLatin1String("title")) return QStringLiteral("Title");
            if (name == QLatin1String("creator")) return QStringLiteral("Author");
            if (name == QLatin1String("description")) return QStringLiteral("Subject");
        } else if (ns == pdf) {
            if (name == QLatin1String("Keywords")) return QStringLiteral("Keywords");
            if (name == QLatin1String("Producer")) return QStringLiteral("Producer");
        } else if (ns == xmp) {
            if (name == QLatin1String("CreatorTool")) return QStringLiteral("Creator");
            if (name == QLatin1String("CreateDate")) return QStringLiteral("CreationDate");
            if (name == QLatin1String("ModifyDate")) return QStringLiteral("ModDate");
        }
        return QString();
    };
    QXmlStreamReader reader(xml);
    int depth = 0, propDepth = -1, nodes = 0, rdfDepth = -1, descriptionDepth = -1;
    int descriptionSerial = 0, pdfaOwner = -1, pdfuaOwner = -1;
    bool pdfaInvalid = false, pdfuaInvalid = false;
    bool descriptionEmptySubject = false, pdfaEmptySubject = false, pdfuaEmptySubject = false;
    bool documentDescription = false, rdfSeen = false, multipleRdf = false;
    QSet<QString> profileFieldsSeen;
    auto profileField = [](const QString &field) { return field.startsWith(QLatin1String("PDFA")) || field.startsWith(QLatin1String("PDFUA")); };
    auto markProfile = [&](const QString &field) {
        if (!profileField(field)) return;
        bool &invalid = field.startsWith(QLatin1String("PDFUA")) ? pdfuaInvalid : pdfaInvalid;
        if (profileFieldsSeen.contains(field)) invalid = true;
        profileFieldsSeen.insert(field);
    };
    auto insertProperty = [&](const QString &field, const QString &value) {
        const bool isA = field == QLatin1String("PDFApart") || field == QLatin1String("PDFAconformance");
        const bool isUA = field == QLatin1String("PDFUApart");
        if (isA || isUA) {
            int &owner = isA ? pdfaOwner : pdfuaOwner;
            bool &invalid = isA ? pdfaInvalid : pdfuaInvalid;
            bool &emptySubject = isA ? pdfaEmptySubject : pdfuaEmptySubject;
            if (owner != -1 && owner != descriptionSerial && !(emptySubject && descriptionEmptySubject)) invalid = true;
            if (owner == -1) emptySubject = descriptionEmptySubject;
            owner = descriptionSerial;
        }
        if (!result.contains(field)) result.insert(field, value);
    };
    QString active, content;
    bool inLi = false, liDefault = false, selectedDefault = false;
    QString liText;
    while (!reader.atEnd() && ++nodes <= 100000 && XBinary::isPdStructNotCanceled(pPdStruct)) {
        reader.readNext();
        if (reader.isDTD() || reader.isEntityReference()) return {};
        if (reader.isStartElement()) {
            if (++depth > 64) return {};
            if (!active.isEmpty() && profileField(active) && depth > propDepth) {
                if (active.startsWith(QLatin1String("PDFUA"))) pdfuaInvalid = true; else pdfaInvalid = true;
            }
            const bool rdfNamespace = reader.namespaceUri() == QLatin1String("http://www.w3.org/1999/02/22-rdf-syntax-ns#");
            if (rdfNamespace && reader.name() == QLatin1String("RDF")) {
                if (rdfSeen) multipleRdf = true;
                rdfSeen = true;
                if (rdfDepth < 0) rdfDepth = depth;
            }
            if (rdfNamespace && reader.name() == QLatin1String("Description") && rdfDepth > 0 && descriptionDepth < 0) {
                descriptionDepth = depth; ++descriptionSerial;
                const auto about = reader.attributes().value(QLatin1String("http://www.w3.org/1999/02/22-rdf-syntax-ns#"), QLatin1String("about"));
                descriptionEmptySubject = !about.isNull() && about.isEmpty();
                documentDescription = depth == rdfDepth + 1 && descriptionEmptySubject &&
                    !reader.attributes().hasAttribute(QLatin1String("http://www.w3.org/1999/02/22-rdf-syntax-ns#"), QLatin1String("nodeID")) &&
                    !reader.attributes().hasAttribute(QLatin1String("http://www.w3.org/1999/02/22-rdf-syntax-ns#"), QLatin1String("ID"));
            }
            QString field = descriptionDepth > 0 ? property(reader.namespaceUri(), reader.name()) : QString();
            if (profileField(field) && (!documentDescription || depth != descriptionDepth + 1)) field.clear();
            if (profileField(field)) {
                const auto rdfUri = QLatin1String("http://www.w3.org/1999/02/22-rdf-syntax-ns#");
                if (reader.attributes().hasAttribute(rdfUri, QLatin1String("resource")) ||
                    reader.attributes().hasAttribute(rdfUri, QLatin1String("parseType")) ||
                    reader.attributes().hasAttribute(rdfUri, QLatin1String("nodeID"))) {
                    if (field.startsWith(QLatin1String("PDFUA"))) pdfuaInvalid = true; else pdfaInvalid = true;
                }
            }
            if (!field.isEmpty() && active.isEmpty()) { markProfile(field); active = field; propDepth = depth; content.clear(); selectedDefault = false; }
            for (const QXmlStreamAttribute &attribute : reader.attributes()) {
                if (descriptionDepth < 0) continue;
                QString fieldAttr = property(attribute.namespaceUri(), attribute.name());
                if (profileField(fieldAttr) && (!documentDescription || depth != descriptionDepth)) fieldAttr.clear();
                if (profileField(fieldAttr) && attribute.value().size() > 65536) {
                    if (fieldAttr.startsWith(QLatin1String("PDFUA"))) pdfuaInvalid = true; else pdfaInvalid = true;
                }
                if (!fieldAttr.isEmpty() && attribute.value().size() <= 65536) { markProfile(fieldAttr); insertProperty(fieldAttr, attribute.value().toString()); }
            }
            if (!active.isEmpty() && reader.name() == QLatin1String("li") && reader.namespaceUri() == QLatin1String("http://www.w3.org/1999/02/22-rdf-syntax-ns#")) {
                const QString lang = reader.attributes().value(QLatin1String("http://www.w3.org/XML/1998/namespace"), QLatin1String("lang")).toString();
                inLi = true; liText.clear(); liDefault = lang == QLatin1String("x-default");
            }
        } else if (reader.isCharacters() && !active.isEmpty()) {
            if (inLi) { if (liText.size() + reader.text().size() > 65536) return {}; liText += reader.text().toString(); }
            else if (depth == propDepth) { if (content.size() + reader.text().size() > 65536) return {}; content += reader.text().toString(); }
        } else if (reader.isEndElement()) {
            if (inLi && reader.name() == QLatin1String("li") && reader.namespaceUri() == QLatin1String("http://www.w3.org/1999/02/22-rdf-syntax-ns#")) {
                const QString value = liText.trimmed();
                if (!value.isEmpty() && (liDefault || (content.trimmed().isEmpty() && !selectedDefault))) content = value;
                if (liDefault && !value.isEmpty()) selectedDefault = true;
                inLi = false; liText.clear();
            }
            if (depth == propDepth && !active.isEmpty()) {
                const QString value = content.trimmed();
                if (!value.isEmpty()) insertProperty(active, value);
                active.clear(); content.clear(); propDepth = -1;
            }
            if (depth == descriptionDepth) descriptionDepth = -1;
            if (depth == rdfDepth) rdfDepth = -1;
            if (--depth < 0) return {};
        }
    }
    if (reader.hasError() || !reader.atEnd() || depth != 0) return {};
    if (pdfaInvalid || multipleRdf) { result.remove(QStringLiteral("PDFApart")); result.remove(QStringLiteral("PDFAconformance")); }
    if (pdfuaInvalid || multipleRdf) result.remove(QStringLiteral("PDFUApart"));
    return result;
}

QString XPDF::getDocumentInfo(const QString &key, PDSTRUCT *pPdStruct)
{
    refreshDeviceCaches();
    QPointer<XPDF> guard(this);
    const PDSTRUCTLIFETIME progressLifetime = retainPdStructLifetime(pPdStruct);
    const quint64 readFailures = getReadFailureGeneration();
    const quint64 generation = getDeviceGeneration();
    static const QStringList cacheKeys = {QStringLiteral("Title"), QStringLiteral("Author"), QStringLiteral("Subject"), QStringLiteral("Keywords"),
                                          QStringLiteral("Creator"), QStringLiteral("Producer"), QStringLiteral("CreationDate"), QStringLiteral("ModDate")};
    QFileDevice *infoFile = qobject_cast<QFileDevice *>(getDevice());
    const QFileInfo info(infoFile ? infoFile->fileName() : QString());
    const qint64 infoSize = infoFile ? infoFile->size() : -1;
    const QDateTime infoModified = info.lastModified();
    const bool cacheable = cacheKeys.contains(key) && infoFile && info.isFile() && infoModified.isValid() &&
                           infoFile->error() == QFileDevice::NoError;
    if (cacheable && XBinary::isPdStructNotCanceled(pPdStruct) && m_documentInfoPositive.contains(key)) return m_documentInfoPositive.value(key);
    const bool knownAbsent = cacheable && XBinary::isPdStructNotCanceled(pPdStruct) && m_documentInfoPrimaryAbsent.contains(key);
    const QString value = knownAbsent ? QString() : getDocumentInfoPrimary(key, pPdStruct);
    if (!guard || (pPdStruct && !isPdStructLifetimeAlive(progressLifetime))) return value;
    if (!value.isEmpty()) {
        if (cacheable && cacheSafeStructure() && pdfHasOnlyClassicXrefs(m_listStartHrefs) && getReadFailureGeneration() == readFailures &&
            generation == getDeviceGeneration() && getDevice() == infoFile && infoFile->size() == infoSize &&
            QFileInfo(infoFile->fileName()).lastModified() == infoModified && infoFile->error() == QFileDevice::NoError &&
            XBinary::isPdStructNotCanceled(pPdStruct)) m_documentInfoPositive.insert(key, value);
        return value;
    }
    if (!m_bXmpInfoScanned) {
        m_xmpInfo = getXmpDocumentInfo(pPdStruct);
        m_bXmpInfoScanned = XBinary::isPdStructNotCanceled(pPdStruct);
    }
    return m_xmpInfo.value(key);
}

QString XPDF::getDecryptedMetaInfoString(QList<XPART> *pListObjects, PDSTRUCT *pPdStruct)
{
    if (!m_bDecryptReady) {
        return QString();
    }

    static const char *const sKeys[] = {"/Title", "/Author", "/Subject", "/Keywords", "/Creator", "/Producer", "/CreationDate", "/ModDate"};
    const qint32 nKeys = static_cast<qint32>(sizeof(sKeys) / sizeof(sKeys[0]));

    QStringList listLines;
    QSet<QString> stSeenKeys;

    const qint32 nCount = pListObjects->count();
    for (qint32 i = 0; (i < nCount) && XBinary::isPdStructNotCanceled(pPdStruct); ++i) {
        const XPART &part = pListObjects->at(i);

        // Only touch objects that actually carry Info keys; then read their raw bytes once for EXACT ciphertext.
        bool bHasInfo = false;
        for (qint32 k = 0; k < nKeys; ++k) {
            if (part.listParts.contains(QString::fromLatin1(sKeys[k]))) {
                bHasInfo = true;
                break;
            }
        }
        if (!bHasInfo) {
            continue;
        }

        const QByteArray baObj = read_array(part.nOffset, qMin<qint64>(65536, getSize() - part.nOffset));

        for (qint32 k = 0; k < nKeys; ++k) {
            const QString sKey = QString::fromLatin1(sKeys[k]);
            if (stSeenKeys.contains(sKey)) {
                continue;
            }

            const QByteArray baRaw = rawStringValueInBuffer(baObj, sKeys[k]);
            if (baRaw.isEmpty()) {
                continue;
            }

            // Info-dictionary values are STRINGS (follow /StrF); use the object's real generation for the key.
            const QByteArray baPlain = m_security.bStringsEncrypted ? decryptContent(baRaw, part.nID, part.nGen) : baRaw;
            QString sValue = decodePdfTextBytes(baPlain);
            // Trim trailing control/whitespace left by block-cipher padding or trailing NULs.
            while (!sValue.isEmpty() && (sValue.at(sValue.size() - 1) <= QChar(' '))) {
                sValue.chop(1);
            }
            if (!sValue.trimmed().isEmpty()) {
                listLines << (sKey.mid(1) + ": " + sValue.trimmed());
                stSeenKeys.insert(sKey);
            }
        }
    }

    return listLines.join(QLatin1String("; "));
}

bool XPDF::isResourcesPresent()
{
    return !getFileParts(FILEPART_STREAM, 1, nullptr).isEmpty();
}

bool XPDF::isMetadataPresent()
{
    return !getMetadataStructs().isEmpty();
}

QVector<XBinary::XRESOURCE_STRUCT> XPDF::getResourceStructs()
{
    QVector<XRESOURCE_STRUCT> listResult;
    const QList<FPART> listStreams = getFileParts(FILEPART_STREAM, -1, nullptr);
    const qint32 nNumberOfStreams = listStreams.count();

    listResult.reserve(nNumberOfStreams);

    for (qint32 i = 0; i < nNumberOfStreams; ++i) {
        const FPART &stream = listStreams.at(i);

        XRESOURCE_STRUCT record = {};
        record.nOffset = stream.nFileOffset;
        record.nSize = stream.nFileSize;
        record.nAddress = offsetToAddress(stream.nFileOffset);
        record.sName = stream.sName;
        record.nType = stream.mapProperties.value(FPART_PROP_FILETYPE, static_cast<quint32>(stream.filePart)).toUInt();
        record.nID = stream.mapProperties.value(FPART_PROP_UID, i).toUInt();

        listResult.append(record);
    }

    return listResult;
}

QVector<XBinary::XMETADATA_STRUCT> XPDF::getMetadataStructs()
{
    static const char *const sKeys[] = {"/Title", "/Author", "/Subject", "/Keywords", "/Creator", "/Producer", "/CreationDate", "/ModDate"};
    static const XMETADATA_ID ids[] = {XMETADATA_ID_TITLE,   XMETADATA_ID_AUTHOR,   XMETADATA_ID_SUBJECT,          XMETADATA_ID_KEYWORDS,
                                       XMETADATA_ID_CREATOR, XMETADATA_ID_PRODUCER, XMETADATA_ID_DATETIME_CREATED, XMETADATA_ID_MODIFICATED};
    const qint32 nNumberOfKeys = static_cast<qint32>(sizeof(sKeys) / sizeof(sKeys[0]));

    QVector<XMETADATA_STRUCT> listResult;
    PDSTRUCT pdStruct = XBinary::createPdStruct();
    QList<XPART> listObjects = getParts(256, &pdStruct);

    if (listObjects.isEmpty()) {
        return listResult;
    }

    const bool bEncrypted = !getEncryptionInfoString(&listObjects, &pdStruct).isEmpty();
    if (bEncrypted && !setupDecryption(QByteArray(), &pdStruct)) {
        return listResult;
    }

    QSet<QString> stSeenKeys;
    const qint32 nNumberOfObjects = listObjects.count();

    for (qint32 i = 0; i < nNumberOfObjects; ++i) {
        XPART &part = listObjects[i];
        QByteArray baObject;

        if (bEncrypted) {
            baObject = read_array(part.nOffset, qMin<qint64>(65536, getSize() - part.nOffset));
        }

        for (qint32 k = 0; k < nNumberOfKeys; ++k) {
            const QString sKey = QString::fromLatin1(sKeys[k]);
            if (stSeenKeys.contains(sKey) || !part.listParts.contains(sKey)) {
                continue;
            }

            QVariant varValue;

            if (bEncrypted) {
                const QByteArray baRaw = rawStringValueInBuffer(baObject, sKeys[k]);
                if (baRaw.isEmpty()) {
                    continue;
                }

                const QByteArray baPlain = m_security.bStringsEncrypted ? decryptContent(baRaw, part.nID, part.nGen) : baRaw;
                QString sValue = decodePdfTextBytes(baPlain);
                while (!sValue.isEmpty() && (sValue.at(sValue.size() - 1) <= QChar(' '))) {
                    sValue.chop(1);
                }
                varValue = _parseValue(sValue.trimmed()).var;
            } else {
                varValue = getFirstStringValueByKey(&part.listParts, sKey, &pdStruct).var;
            }

            if (varValue.toString().isEmpty()) {
                continue;
            }

            XMETADATA_STRUCT record = {};
            record.nOffset = part.nOffset;
            record.nSize = part.nSize;
            record.nAddress = offsetToAddress(part.nOffset);
            record.id = ids[k];
            record.sName = sKey.mid(1);
            record.varValue = varValue;

            listResult.append(record);
            stSeenKeys.insert(sKey);
        }
    }

    const QList<FPART> listStreams = getFileParts(FILEPART_STREAM, -1, &pdStruct);
    const FPART_PROP streamProperties[] = {FPART_PROP_WIDTH, FPART_PROP_HEIGHT, FPART_PROP_BITSPERCOMPONENT, FPART_PROP_COLORSPACE};
    const XMETADATA_ID streamPropertyIDs[] = {XMETADATA_ID_FRAME_WIDTH, XMETADATA_ID_FRAME_HEIGHT, XMETADATA_ID_BIT_DEPTH, XMETADATA_ID_COLOR_SPACE};
    const QString streamPropertyNames[] = {QString("Width"), QString("Height"), QString("Bits per component"), QString("Color space")};
    const qint32 nNumberOfStreamProperties = static_cast<qint32>(sizeof(streamProperties) / sizeof(FPART_PROP));

    for (qint32 i = 0; i < listStreams.count(); ++i) {
        const FPART &stream = listStreams.at(i);

        for (qint32 j = 0; j < nNumberOfStreamProperties; ++j) {
            const FPART_PROP property = streamProperties[j];
            if (!stream.mapProperties.contains(property)) {
                continue;
            }

            const QVariant varValue = stream.mapProperties.value(property);
            if (varValue.toString().isEmpty()) {
                continue;
            }

            XMETADATA_STRUCT record = {};
            record.nOffset = stream.nFileOffset;
            record.nSize = stream.nFileSize;
            record.nAddress = offsetToAddress(stream.nFileOffset);
            record.id = streamPropertyIDs[j];
            record.sName = QString("%1: %2").arg(stream.sName, streamPropertyNames[j]);
            record.varValue = varValue;
            listResult.append(record);
        }
    }

    return listResult;
}

QString XPDF::getLinearizedInfoString(QList<XPART> *pListObjects, PDSTRUCT *pPdStruct)
{
    QString sResult;

    const qint32 nCount = pListObjects->count();

    for (qint32 i = 0; (i < nCount) && XBinary::isPdStructNotCanceled(pPdStruct); ++i) {
        QList<QString> &listParts = (*pListObjects)[i].listParts;

        if (listParts.contains(QLatin1String("/Linearized"))) {
            sResult = tr("Linearized");

            const XVARIANT vL = getFirstStringValueByKey(&listParts, QLatin1String("/L"), pPdStruct);
            if (!vL.var.isNull()) {
                const qint64 nDeclared = vL.var.toLongLong();
                const qint64 nActual = getSize();
                if ((nDeclared > 0) && (nDeclared != nActual)) {
                    // A declared length that disagrees with the file size flags appended/tampered data.
                    sResult += QString(" (%1 L=%2, %3=%4)").arg(tr("declared")).arg(nDeclared).arg(tr("actual")).arg(nActual);
                }
            }

            break;
        }
    }

    return sResult;
}

QString XPDF::getSuspiciousInfoString(QList<XPART> *pListObjects, PDSTRUCT *pPdStruct)
{
    static const char *const sTriggers[] = {"/OpenAction", "/AA",         "/JavaScript", "/JS",        "/Launch",   "/EmbeddedFile",
                                            "/URI",        "/SubmitForm", "/GoToR",      "/RichMedia", "/AcroForm", "/XFA"};
    const qint32 nTriggers = static_cast<qint32>(sizeof(sTriggers) / sizeof(sTriggers[0]));

    QSet<QString> stFound;
    const qint32 nCount = pListObjects->count();

    // 1) Enumerated object dictionaries (dictionaries are never compressed, so their keys are visible here).
    for (qint32 i = 0; (i < nCount) && XBinary::isPdStructNotCanceled(pPdStruct); ++i) {
        const QList<QString> &listParts = pListObjects->at(i).listParts;
        for (qint32 t = 0; t < nTriggers; ++t) {
            const QString sTrigger = QString::fromLatin1(sTriggers[t]);
            if (listParts.contains(sTrigger)) {
                stFound.insert(sTrigger);
            }
        }
    }

    // 2) Object streams (/ObjStm) hide compressed dictionaries; decompress and scan their bytes.
    for (qint32 i = 0; (i < nCount) && XBinary::isPdStructNotCanceled(pPdStruct); ++i) {
        if (static_cast<qint32>(stFound.count()) >= nTriggers) {
            break;  // everything already found
        }

        const XPART &part = pListObjects->at(i);
        if (!part.listParts.contains(QLatin1String("/ObjStm"))) {
            continue;
        }
        if (isEncryptedButLocked()) {
            continue;  // cannot decrypt: do not scan ciphertext
        }

        XPART full = handleXpart(part.nOffset, part.nID, -1, pPdStruct, true, &m_mapObjIdOffset);
        if (full.listStreams.isEmpty()) {
            continue;
        }

        const QStringList listFilters = _resolveFilterList(&(full.listParts), QLatin1String("/Filter"), pPdStruct);
        const HANDLE_METHOD hm = listFilters.isEmpty() ? HANDLE_METHOD_STORE : pdfFilterToHandleMethod(listFilters.last());

        const STREAM &stream = full.listStreams.at(0);
        const qint64 nFileSize = getSize();
        if ((stream.nOffset < 0) || (stream.nOffset > nFileSize) || (stream.nSize <= 0) || (stream.nSize > PDF_DEFAULT_DECODE_OUTPUT_LIMIT) ||
            (stream.nSize > (nFileSize - stream.nOffset))) {
            continue;
        }

        QByteArray baRaw = read_array(stream.nOffset, stream.nSize);
        if (m_bDecryptReady && m_security.bStreamsEncrypted) {
            baRaw = decryptContent(baRaw, part.nID, full.nGen);  // decrypt the ObjStm (id+gen) before scanning
        }
        QByteArray baDecoded;
        if (hm == HANDLE_METHOD_STORE) {
            baDecoded = baRaw;
        } else {
            decompressPdfBuffer(baRaw, hm, 100 * 1024 * 1024, &baDecoded, pPdStruct);  // bound inflate (bomb guard)
        }

        for (qint32 t = 0; t < nTriggers; ++t) {
            const QString sTrigger = QString::fromLatin1(sTriggers[t]);
            if (stFound.contains(sTrigger)) {
                continue;
            }
            if (baDecoded.contains(QByteArray(sTriggers[t]))) {
                stFound.insert(sTrigger);
            }
        }
    }

    if (stFound.isEmpty()) {
        return QString();
    }

    QStringList listOut;
    for (qint32 t = 0; t < nTriggers; ++t) {
        const QString sTrigger = QString::fromLatin1(sTriggers[t]);
        if (stFound.contains(sTrigger)) {
            listOut << sTrigger;
        }
    }

    return tr("Suspicious") + ": " + listOut.join(QLatin1String(", "));
}

QList<XBinary::FPART> XPDF::getFileParts(quint32 nFileParts, qint32 nLimit, PDSTRUCT *pPdStruct)
{
    return getFilePartsWithDecodeLimit(nFileParts, nLimit, PDF_DEFAULT_DECODE_OUTPUT_LIMIT, pPdStruct);
}

QList<XBinary::FPART> XPDF::getFilePartsWithDecodeLimit(quint32 nFileParts, qint32 nLimit, qint64 nDecodeOutputLimit, PDSTRUCT *pPdStruct)
{
    QList<XBinary::FPART> listResult;

    PDSTRUCT pdStructEmpty = XBinary::createPdStruct();
    if (!pPdStruct) {
        pPdStruct = &pdStructEmpty;
    }
    const PDSTRUCTLIFETIME progressLifetime = retainPdStructLifetime(pPdStruct);
    bool bProgressOwnerAlive = progressLifetime.isValid();
    if (!bProgressOwnerAlive) return listResult;

    const qint64 totalSize = getSize();

    const qint64 nParserOutputLimit = pdfDecodeOutputLimit(nDecodeOutputLimit);
    scanStructure(pPdStruct, nParserOutputLimit);
    bProgressOwnerAlive = isPdStructLifetimeAlive(progressLifetime);
    if (!bProgressOwnerAlive) return {};

    const qint64 nHeaderOffset = qMax<qint64>(0, m_nHeaderOffset);
    const qint32 nNumberOfFrefs = m_listStartHrefs.count();
    const qint32 nNumberOfObjects = m_listObjectsCache.count();

    qint64 nMaxOffset = 0;

    if (nFileParts & FILEPART_SIGNATURE) {
        const OS_STRING osHeader = _readPDFString(nHeaderOffset, 20, pPdStruct);
        listResult.append(makeFilePart(FILEPART_SIGNATURE, nHeaderOffset, osHeader.nSize, nNumberOfFrefs ? tr("Signature") : tr("Header")));
    }

    if (nNumberOfFrefs) {
        for (qint32 j = 0; bProgressOwnerAlive && (j < nNumberOfFrefs) && XBinary::isPdStructNotCanceled(pPdStruct); ++j) {
            const STARTHREF &startxref = m_listStartHrefs.at(j);

            if (startxref.bIsXref && (nFileParts & FILEPART_TABLE)) {
                listResult.append(makeFilePart(FILEPART_TABLE, startxref.nXrefOffset, startxref.nFooterOffset - startxref.nXrefOffset, QStringLiteral("xref")));
            }

            if (nFileParts & FILEPART_FOOTER) {
                listResult.append(makeFilePart(FILEPART_FOOTER, startxref.nFooterOffset, startxref.nFooterSize, tr("Footer")));
            }
        }

        nMaxOffset = m_listStartHrefs.at(nNumberOfFrefs - 1).nFooterOffset + m_listStartHrefs.at(nNumberOfFrefs - 1).nFooterSize;
    } else {
        const OS_STRING osHeader = _readPDFString(nHeaderOffset, 20, pPdStruct);
        nMaxOffset = nHeaderOffset + osHeader.nSize;
    }

    for (qint32 i = 0; bProgressOwnerAlive && (i < nNumberOfObjects) && XBinary::isPdStructNotCanceled(pPdStruct); ++i) {
        const OBJECT &o = m_listObjectsCache.at(i);
        const qint64 nEnd = o.nOffset + o.nSize;
        if (nEnd > nMaxOffset) {
            nMaxOffset = nEnd;
        }
    }

    if (nMaxOffset > totalSize) {
        nMaxOffset = totalSize;
    }

    if (nFileParts & FILEPART_DATA) {
        listResult.append(makeFilePart(FILEPART_DATA, 0, nMaxOffset, tr("Data")));
    }

    if ((nFileParts & FILEPART_STREAM) || (nFileParts & FILEPART_OBJECT)) {
        QSet<qint32> stPaletteObjectIds;
        QMap<qint32, QString> mapEmbeddedNames;  // embedded-file object id -> declared name

        const qint32 _nFreeIndex = XBinary::getFreeIndex(pPdStruct);
        XBinary::setPdStructInit(pPdStruct, _nFreeIndex, nNumberOfObjects);

        for (qint32 i = 0; bProgressOwnerAlive && (i < nNumberOfObjects) && XBinary::isPdStructNotCanceled(pPdStruct); ++i) {
            // Honour the part cap requested by _getMemoryMap (which passes 1000); the old code ignored nLimit.
            if ((nLimit != -1) && (listResult.count() >= nLimit)) {
                break;
            }

            const OBJECT &object = m_listObjectsCache.at(i);

            if (nFileParts & FILEPART_OBJECT) {
                listResult.append(makeFilePart(FILEPART_OBJECT, object.nOffset, object.nSize, QString("%1 %2").arg(tr("Object")).arg(QString::number(object.nID))));
            }

            if (nFileParts & FILEPART_STREAM) {
                XPART xpart = handleXpart(object.nOffset, object.nID, -1, pPdStruct, true, &m_mapObjIdOffset);
                bProgressOwnerAlive = isPdStructLifetimeAlive(progressLifetime);
                if (!bProgressOwnerAlive) return {};

                // Collect /Filespec -> embedded-file name so streams can carry their real filename.
                {
                    const QString sFileName = _resolveFilespecName(&(xpart.listParts), pPdStruct);
                    if (!sFileName.isEmpty()) {
                        const qint32 nEfId = _resolveEmbeddedRefId(&(xpart.listParts), pPdStruct);
                        if (nEfId > 0) {
                            mapEmbeddedNames.insert(nEfId, sFileName);
                        }
                    }
                }

                qint32 nNumberOfStreams = xpart.listStreams.count();

                for (qint32 j = 0; bProgressOwnerAlive && (j < nNumberOfStreams) && XBinary::isPdStructNotCanceled(pPdStruct); ++j) {
                    const STREAM &stream = xpart.listStreams.at(j);

                    XBinary::FPART record =
                        makeFilePart(XBinary::FILEPART_STREAM, stream.nOffset, stream.nSize, QString("%1 obj (%2)").arg(tr("Stream")).arg(QString::number(object.nID)));
                    // Carry the object number AND generation so unpackCurrent derives the correct per-object key.
                    // Use xpart.nGen -- parsed from the actual "N G obj" header, so it is right regardless of whether
                    // the object was discovered via a classic xref table or a cross-reference stream.
                    record.mapProperties.insert(FPART_PROP_UID, static_cast<qint64>(object.nID));
                    record.mapProperties.insert(FPART_PROP_GEN, static_cast<qint64>(xpart.nGen));

                    // Resolve /Filter as an ordered list (single name or array). The terminal filter drives
                    // the decode; a multi-filter cascade cannot be undone by a single method, so it stays stored.
                    const QStringList listFilters = _resolveFilterList(&(xpart.listParts), QLatin1String("/Filter"), pPdStruct);
                    const bool bCascade = (listFilters.count() > 1);
                    const QString sFilter = listFilters.isEmpty() ? QString() : listFilters.last();
                    const QString sFilterDisplay = listFilters.join(QLatin1Char(' '));
                    const QString sSubtype = getFirstStringValueByKey(&(xpart.listParts), QLatin1String("/Subtype"), pPdStruct).var.toString();

                    if (!sFilterDisplay.isEmpty()) {
                        record.mapProperties.insert(FPART_PROP_FILTERNAME, sFilterDisplay);
                    }
                    if (!sSubtype.isEmpty()) {
                        record.mapProperties.insert(FPART_PROP_SUBTYPE, sSubtype);
                    }
                    // Mark the XMP /Metadata stream: it is stored in the clear when /EncryptMetadata is false, so
                    // unpackCurrent must not decrypt it. (/Type wins over the /Subtype /XML it also carries.)
                    if (getFirstStringValueByKey(&(xpart.listParts), QLatin1String("/Type"), pPdStruct).var.toString() == QLatin1String("/Metadata")) {
                        record.mapProperties.insert(FPART_PROP_SUBTYPE, QLatin1String("/Metadata"));
                    }

                    const HANDLE_METHOD decompressMethod = bCascade ? HANDLE_METHOD_STORE : pdfFilterToHandleMethod(sFilter);

#ifdef QT_DEBUG
                    if (!bCascade && !isKnownStorePdfFilter(sFilter) && (decompressMethod == HANDLE_METHOD_STORE)) {
                        qDebug() << "Unknown filter:" << sFilter << xpart.listParts << record.sName;
                    }
#endif

                    record.mapProperties.insert(FPART_PROP_HANDLEMETHOD, decompressMethod);

                    if (sSubtype == QLatin1String("/Image")) {
                        const qint32 nWidth = getFirstStringValueByKey(&(xpart.listParts), QLatin1String("/Width"), pPdStruct).var.toInt();
                        const qint32 nHeight = getFirstStringValueByKey(&(xpart.listParts), QLatin1String("/Height"), pPdStruct).var.toInt();
                        const qint32 nBitsPerComponent = getFirstStringValueByKey(&(xpart.listParts), QLatin1String("/BitsPerComponent"), pPdStruct).var.toInt();

                        QString sColorSpace;
                        QString sBaseColorSpace;
                        QByteArray baPalette;

                        {
                            const qint32 nParts = xpart.listParts.count();

                            for (qint32 p = 0; bProgressOwnerAlive && (p + 1 < nParts) && XBinary::isPdStructNotCanceled(pPdStruct); ++p) {
                                if (xpart.listParts.at(p) == QLatin1String("/ColorSpace")) {
                                    const QString &sNext = xpart.listParts.at(p + 1);

                                    // Gather the colour-space array tokens from either an inline array or an
                                    // indirectly-referenced object ("/ColorSpace N 0 R").
                                    QStringList listTokens;
                                    QString sSimpleColorSpace;

                                    if (sNext == QLatin1String("[")) {
                                        for (qint32 q = p + 2; q < nParts; ++q) {
                                            if (xpart.listParts.at(q) == QLatin1String("]")) {
                                                break;
                                            }
                                            listTokens.append(xpart.listParts.at(q));
                                        }
                                    } else if (_isIndirectRef(sNext)) {
                                        const quint64 nCsId = static_cast<quint64>(sNext.section(QChar(' '), 0, 0).toLongLong());
                                        const qint64 nCsOffset = resolveObjectOffset(nCsId, &m_mapObjIdOffset, object.nOffset, pPdStruct);
                                        bProgressOwnerAlive = isPdStructLifetimeAlive(progressLifetime);
                                        if (!bProgressOwnerAlive) return {};
                                        if (nCsOffset != -1) {
                                            XPART csPart = handleXpart(nCsOffset, static_cast<qint32>(nCsId), -1, pPdStruct, false, &m_mapObjIdOffset);
                                            bProgressOwnerAlive = isPdStructLifetimeAlive(progressLifetime);
                                            if (!bProgressOwnerAlive) return {};
                                            const qint32 nCsParts = csPart.listParts.count();
                                            const qint32 nOpen = csPart.listParts.indexOf(QLatin1String("["));
                                            if (nOpen != -1) {
                                                for (qint32 q = nOpen + 1; q < nCsParts; ++q) {
                                                    if (csPart.listParts.at(q) == QLatin1String("]")) {
                                                        break;
                                                    }
                                                    listTokens.append(csPart.listParts.at(q));
                                                }
                                            }
                                        }
                                    } else {
                                        sSimpleColorSpace = sNext;
                                    }

                                    if (!listTokens.isEmpty()) {
                                        sColorSpace = listTokens.at(0);

                                        if ((sColorSpace == QLatin1String("/Indexed")) && (listTokens.count() >= 3)) {
                                            sBaseColorSpace = listTokens.at(1);

                                            if (listTokens.count() >= 4) {
                                                QString sPaletteToken = listTokens.at(3);

                                                if (sPaletteToken.startsWith(QLatin1Char('<')) && sPaletteToken.endsWith(QLatin1Char('>'))) {
                                                    const qint64 nInlinePaletteLimit = qMin(nParserOutputLimit, PDF_PALETTE_DECODE_OUTPUT_LIMIT);
                                                    if (sPaletteToken.size() <= (2 * nInlinePaletteLimit) + 2) {
                                                        const QString sPaletteHex = sPaletteToken.mid(1, sPaletteToken.length() - 2);
                                                        baPalette = QByteArray::fromHex(sPaletteHex.toLatin1());
                                                    }
                                                } else if (sPaletteToken.endsWith(QLatin1String(" R")) ||
                                                           ((listTokens.count() >= 6) && (listTokens.at(5) == QLatin1String("R")))) {
                                                    QString sObjRef;
                                                    if (sPaletteToken.endsWith(QLatin1String(" R"))) {
                                                        sObjRef = sPaletteToken;
                                                    } else {
                                                        sObjRef = sPaletteToken + " " + listTokens.at(4) + " R";
                                                    }

                                                    const quint64 nPalId = static_cast<quint64>(sObjRef.section(QChar(' '), 0, 0).toLongLong());
                                                    // Resolve via the object index (O(log K)); the old code scanned the whole file per image.
                                                    qint64 nPaletteObjOffset = resolveObjectOffset(nPalId, &m_mapObjIdOffset, object.nOffset, pPdStruct);
                                                    bProgressOwnerAlive = isPdStructLifetimeAlive(progressLifetime);
                                                    if (!bProgressOwnerAlive) return {};

                                                    if (nPaletteObjOffset != -1) {
                                                        const qint32 nPalObjId = static_cast<qint32>(nPalId);
                                                        stPaletteObjectIds.insert(nPalObjId);
                                                        XPART palPart = handleXpart(nPaletteObjOffset, nPalObjId, -1, pPdStruct, true, &m_mapObjIdOffset);
                                                        bProgressOwnerAlive = isPdStructLifetimeAlive(progressLifetime);
                                                        if (!bProgressOwnerAlive) return {};

                                                        if (palPart.listStreams.count() > 0) {
                                                            const STREAM &palStream = palPart.listStreams.at(0);
                                                            const qint64 nPaletteOutputLimit = qMin(nParserOutputLimit, PDF_PALETTE_DECODE_OUTPUT_LIMIT);
                                                            QByteArray baRawPalette;
                                                            if ((palStream.nOffset >= 0) && (palStream.nSize >= 0) && (palStream.nSize <= nPaletteOutputLimit) &&
                                                                (palStream.nOffset <= totalSize) && (palStream.nSize <= totalSize - palStream.nOffset)) {
                                                                baRawPalette = read_array_process(palStream.nOffset, palStream.nSize, pPdStruct);
                                                            }
                                                            bProgressOwnerAlive = isPdStructLifetimeAlive(progressLifetime);
                                                            if (!bProgressOwnerAlive) return {};

                                                            QString sPalFilter;
                                                            qint32 nPalParts = palPart.listParts.count();
                                                            for (qint32 f = 0; f < nPalParts - 1; ++f) {
                                                                if (palPart.listParts.at(f) == QLatin1String("/Filter")) {
                                                                    sPalFilter = palPart.listParts.at(f + 1);
                                                                    break;
                                                                }
                                                            }

                                                            if (!sPalFilter.isEmpty() && (sPalFilter != QLatin1String("/None"))) {
                                                                const HANDLE_METHOD palMethod = pdfFilterToHandleMethod(sPalFilter);

                                                                if (palMethod != HANDLE_METHOD_STORE) {
                                                                    QByteArray baDecodedPalette;

                                                                    const bool bPaletteDecoded =
                                                                        decompressPdfBuffer(baRawPalette, palMethod, nPaletteOutputLimit, &baDecodedPalette, pPdStruct);
                                                                    bProgressOwnerAlive = isPdStructLifetimeAlive(progressLifetime);
                                                                    if (!bProgressOwnerAlive) return {};
                                                                    if (bPaletteDecoded && !baDecodedPalette.isEmpty()) {
                                                                        baPalette = baDecodedPalette;
                                                                    }
                                                                }
                                                            } else {
                                                                baPalette = baRawPalette;
                                                            }
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                    } else if (!sSimpleColorSpace.isEmpty()) {
                                        sColorSpace = sSimpleColorSpace;
                                    }

                                    break;
                                }
                            }
                        }

                        record.mapProperties.insert(FPART_PROP_WIDTH, nWidth);
                        record.mapProperties.insert(FPART_PROP_HEIGHT, nHeight);
                        record.mapProperties.insert(FPART_PROP_BITSPERCOMPONENT, nBitsPerComponent);

                        if (!sColorSpace.isEmpty()) {
                            record.mapProperties.insert(FPART_PROP_COLORSPACE, sColorSpace);
                        }

                        if (!sBaseColorSpace.isEmpty()) {
                            record.mapProperties.insert(FPART_PROP_BASECOLORSPACE, sBaseColorSpace);
                        }

                        if (!baPalette.isEmpty()) {
                            record.mapProperties.insert(FPART_PROP_PALETTE, baPalette);
                        }

                        if (sFilter == QLatin1String("/DCTDecode")) {
                            record.mapProperties.insert(FPART_PROP_FILETYPE, XBinary::FT_JPEG);
                            record.mapProperties.insert(FPART_PROP_EXT, QStringLiteral("jpg"));
                            record.mapProperties.insert(FPART_PROP_INFO, QString("%1 JPEG (%2 x %3) [%4] %5")
                                                                             .arg(tr("Image"))
                                                                             .arg(QString::number(nWidth))
                                                                             .arg(QString::number(nHeight))
                                                                             .arg(QString::number(nBitsPerComponent))
                                                                             .arg(sColorSpace));
                        } else if (sFilter == QLatin1String("/CCITTFaxDecode")) {
                            qint32 nCcittK = 0;  // ISO 32000 default for /K is 0 (Group 3 1-D), not Group 4
                            XBinary::XVARIANT varK = getFirstStringValueByKey(&(xpart.listParts), QLatin1String("/K"), pPdStruct);
                            if (!varK.var.isNull()) {
                                nCcittK = varK.var.toInt();
                            }
                            record.mapProperties.insert(FPART_PROP_HANDLEMETHOD, HANDLE_METHOD_PDF_CCITTIMAGE);
                            record.mapProperties.insert(FPART_PROP_CCITTK, nCcittK);
                            record.mapProperties.insert(FPART_PROP_EXT, QStringLiteral("tif"));
                            record.mapProperties.insert(FPART_PROP_INFO, QString("%1 CCITT (%2 x %3) [%4]")
                                                                             .arg(tr("Image"))
                                                                             .arg(QString::number(nWidth))
                                                                             .arg(QString::number(nHeight))
                                                                             .arg(QString::number(nBitsPerComponent)));
                        } else {
                            record.mapProperties.insert(FPART_PROP_HANDLEMETHOD2, decompressMethod);
                            record.mapProperties.insert(FPART_PROP_HANDLEMETHOD, HANDLE_METHOD_PDF_IMAGEDATA);
                            record.mapProperties.insert(FPART_PROP_FILETYPE, XBinary::FT_PNG);
                            record.mapProperties.insert(FPART_PROP_EXT, QStringLiteral("png"));
                            record.mapProperties.insert(FPART_PROP_INFO, QString("%1 RAW (%2 x %3) [%4] %5 %6")
                                                                             .arg(tr("Image"))
                                                                             .arg(QString::number(nWidth))
                                                                             .arg(QString::number(nHeight))
                                                                             .arg(QString::number(nBitsPerComponent))
                                                                             .arg(sColorSpace)
                                                                             .arg(sFilterDisplay));
                        }
                    } else {
                        const bool bHasLength1 = !getFirstStringValueByKey(&(xpart.listParts), QLatin1String("/Length1"), pPdStruct).var.isNull();
                        const bool bHasLength2 = !getFirstStringValueByKey(&(xpart.listParts), QLatin1String("/Length2"), pPdStruct).var.isNull();
                        const bool bHasLength3 = !getFirstStringValueByKey(&(xpart.listParts), QLatin1String("/Length3"), pPdStruct).var.isNull();
                        const bool bEmbeddedFile =
                            (getFirstStringValueByKey(&(xpart.listParts), QLatin1String("/Type"), pPdStruct).var.toString() == QLatin1String("/EmbeddedFile"));

                        if (sSubtype == QLatin1String("/XML")) {
                            record.mapProperties.insert(FPART_PROP_EXT, QStringLiteral("xml"));
                            record.mapProperties.insert(FPART_PROP_FILETYPE, FT_XML);
                        } else if ((sSubtype == QLatin1String("/Type1C")) || (sSubtype == QLatin1String("/CIDFontType0C"))) {
                            record.mapProperties.insert(FPART_PROP_EXT, QStringLiteral("cff"));
                        } else if (bHasLength1 && bHasLength2 && bHasLength3) {
                            // Type1 (PFB/eexec) font program: /Length1 /Length2 /Length3, NOT an sfnt.
                            record.mapProperties.insert(FPART_PROP_EXT, QStringLiteral("pfb"));
                        } else if (bHasLength1) {
                            // FontFile2 -> TrueType/sfnt.
                            record.mapProperties.insert(FPART_PROP_EXT, QStringLiteral("ttf"));
                            record.mapProperties.insert(FPART_PROP_FILETYPE, FT_TTF);
                        } else if (sSubtype.isEmpty() && !getFirstStringValueByKey(&(xpart.listParts), QLatin1String("/N"), pPdStruct).var.isNull()) {
                            bool bIsICC = false;

                            if (decompressMethod == HANDLE_METHOD_STORE) {
                                if (stream.nSize >= 40) {
                                    bIsICC = (read_uint32(stream.nOffset + 36, true) == 0x61637370);
                                }
                            } else if (stream.nSize >= 40) {
                                qint64 nReadSize = qMin(stream.nSize, (qint64)256);
                                QByteArray baRaw = read_array(stream.nOffset, nReadSize);
                                QByteArray baHeader;
                                decompressPdfBuffer(baRaw, decompressMethod, 40, &baHeader, pPdStruct);
                                bProgressOwnerAlive = isPdStructLifetimeAlive(progressLifetime);
                                if (!bProgressOwnerAlive) return {};

                                if (baHeader.size() >= 40) {
                                    quint32 nSig = readUInt32BE(baHeader, 36);
                                    bIsICC = (nSig == 0x61637370);
                                }
                            }

                            if (bIsICC) {
                                record.mapProperties.insert(FPART_PROP_EXT, QStringLiteral("icc"));
                                record.mapProperties.insert(FPART_PROP_FILETYPE, FT_ICC);
                            } else if (decompressMethod != HANDLE_METHOD_STORE) {
                                record.mapProperties.insert(FPART_PROP_EXT, QStringLiteral("dat"));
                            } else {
                                record.mapProperties.insert(FPART_PROP_EXT, QStringLiteral("bin"));
                            }
                        } else if (sFilter == QLatin1String("/DCTDecode")) {
                            record.mapProperties.insert(FPART_PROP_EXT, QStringLiteral("jpg"));
                        } else if (sFilter == QLatin1String("/CCITTFaxDecode")) {
                            record.mapProperties.insert(FPART_PROP_EXT, QStringLiteral("bin"));
                        } else if ((decompressMethod == HANDLE_METHOD_STORE) && (stream.nSize >= 4)) {
                            quint32 nMagic = read_uint32(stream.nOffset, true);
                            if (nMagic == 0x00010000) {
                                record.mapProperties.insert(FPART_PROP_EXT, QStringLiteral("ttf"));
                                record.mapProperties.insert(FPART_PROP_FILETYPE, FT_TTF);
                            } else if ((stream.nSize >= 40) && (read_uint32(stream.nOffset + 36, true) == 0x61637370)) {
                                record.mapProperties.insert(FPART_PROP_EXT, QStringLiteral("icc"));
                                record.mapProperties.insert(FPART_PROP_FILETYPE, FT_ICC);
                            } else {
                                record.mapProperties.insert(FPART_PROP_EXT, QStringLiteral("bin"));
                            }
                        } else if (decompressMethod != HANDLE_METHOD_STORE) {
                            record.mapProperties.insert(FPART_PROP_EXT, QStringLiteral("dat"));
                        } else {
                            record.mapProperties.insert(FPART_PROP_EXT, QStringLiteral("bin"));
                        }

                        QStringList listInfo;
                        if (bEmbeddedFile) {
                            listInfo << tr("Embedded file");
                        }
                        if (!sSubtype.isEmpty()) {
                            listInfo << sSubtype;
                        }
                        if (!sFilterDisplay.isEmpty()) {
                            listInfo << sFilterDisplay;
                        }
                        if (!listInfo.isEmpty()) {
                            record.mapProperties.insert(FPART_PROP_INFO, listInfo.join(QLatin1String(" ")));
                        }
                    }

                    listResult.append(record);
                }
            }

            bProgressOwnerAlive = XBinary::setPdStructCurrentIncrementChecked(pPdStruct, _nFreeIndex, progressLifetime);
            if (!bProgressOwnerAlive) return {};
        }

        if (bProgressOwnerAlive) {
            XBinary::setPdStructFinished(pPdStruct, _nFreeIndex);
        }

        // Post-pass: relabel palette streams and attach embedded-file names, matching by object id.
        if (!stPaletteObjectIds.isEmpty() || !mapEmbeddedNames.isEmpty()) {
            qint32 nResultCount = listResult.count();
            for (qint32 r = 0; r < nResultCount; ++r) {
                if (listResult.at(r).filePart != XBinary::FILEPART_STREAM) {
                    continue;
                }

                const QString sName = listResult.at(r).sName;
                const qint32 nParenOpen = sName.indexOf(QLatin1Char('('));
                const qint32 nParenClose = sName.indexOf(QLatin1Char(')'));
                if ((nParenOpen == -1) || (nParenClose == -1) || (nParenClose <= nParenOpen)) {
                    continue;
                }

                const qint32 nObjId = sName.mid(nParenOpen + 1, nParenClose - nParenOpen - 1).toInt();

                if (stPaletteObjectIds.contains(nObjId)) {
                    listResult[r].mapProperties.insert(FPART_PROP_HANDLEMETHOD2, listResult[r].mapProperties.value(FPART_PROP_HANDLEMETHOD, HANDLE_METHOD_STORE));
                    listResult[r].mapProperties.insert(FPART_PROP_EXT, QStringLiteral("pal"));
                    listResult[r].mapProperties.insert(FPART_PROP_FILETYPE, FT_PAL);
                    listResult[r].mapProperties.insert(FPART_PROP_HANDLEMETHOD, HANDLE_METHOD_PDF_PALETTE);
                    listResult[r].mapProperties.insert(FPART_PROP_INFO, tr("Color palette") + QString(" (PAL)"));
                }

                if (mapEmbeddedNames.contains(nObjId)) {
                    listResult[r].mapProperties.insert(FPART_PROP_ORIGINALNAME, mapEmbeddedNames.value(nObjId));
                }
            }
        }
    }

    if (nFileParts & FILEPART_OVERLAY) {
        if (nMaxOffset < totalSize) {
            listResult.append(makeFilePart(FILEPART_OVERLAY, nMaxOffset, totalSize - nMaxOffset, tr("Overlay")));
        }
    }

    return listResult;
}

QMap<XBinary::UNPACK_PROP, QVariant> XPDF::getDefaultUnpackProperties()
{
    QMap<XBinary::UNPACK_PROP, QVariant> result = XBinary::getDefaultUnpackProperties();

    return result;
}

bool XPDF::initUnpack(UNPACK_STATE *pState, const QMap<UNPACK_PROP, QVariant> &mapProperties, PDSTRUCT *pPdStruct)
{
    if (!pState) {
        return false;
    }

    qint64 nDecodeOutputLimit = -1;
    if (!XBinary::getUnpackOutputLimit(mapProperties, &nDecodeOutputLimit)) {
        return false;
    }

    PDSTRUCT pdStructEmpty = XBinary::createPdStruct();
    if (!pPdStruct) {
        pPdStruct = &pdStructEmpty;
    }
    const PDSTRUCTLIFETIME progressLifetime = retainPdStructLifetime(pPdStruct);
    if (!progressLifetime.isValid()) return false;

    pState->nCurrentOffset = 0;
    pState->nTotalSize = getSize();
    pState->nCurrentIndex = 0;
    pState->mapUnpackProperties = mapProperties;
    pState->pContext = nullptr;

    // Enable decryption (empty user password) so encrypted streams extract as plaintext.
    setupDecryption(QByteArray(), pPdStruct);
    if (!isPdStructLifetimeAlive(progressLifetime)) return false;

    QList<XBinary::FPART> listStreams = getFilePartsWithDecodeLimit(FILEPART_STREAM, -1, nDecodeOutputLimit, pPdStruct);
    if (!isPdStructLifetimeAlive(progressLifetime)) return false;

    if (XBinary::isPdStructNotCanceled(pPdStruct)) {
        UNPACK_CONTEXT *pContext = new UNPACK_CONTEXT;
        pContext->listStreams = listStreams;
        pContext->nCurrentStreamIndex = 0;

        pState->pContext = pContext;
        pState->nNumberOfRecords = listStreams.count();

        return true;
    }

    return false;
}

XBinary::ARCHIVERECORD XPDF::infoCurrent(UNPACK_STATE *pState, PDSTRUCT *pPdStruct)
{
    Q_UNUSED(pPdStruct)

    XBinary::ARCHIVERECORD result = {};

    if (!pState || !pState->pContext) {
        return result;
    }

    UNPACK_CONTEXT *pContext = static_cast<UNPACK_CONTEXT *>(pState->pContext);

    if (pContext->nCurrentStreamIndex < 0 || pContext->nCurrentStreamIndex >= pContext->listStreams.count()) {
        return result;
    }

    const XBinary::FPART &stream = pContext->listStreams.at(pContext->nCurrentStreamIndex);

    result.nStreamOffset = stream.nFileOffset;
    result.nStreamSize = stream.nFileSize;

    QString sFileName = stream.sName;
    static const QRegularExpression reInvalidChars(QStringLiteral("[/\\\\:*?\"<>|]"));
    sFileName.replace(reInvalidChars, QStringLiteral("_"));

    HANDLE_METHOD primaryMethod = (HANDLE_METHOD)stream.mapProperties.value(FPART_PROP_HANDLEMETHOD, HANDLE_METHOD_STORE).toInt();
    QString sExt = stream.mapProperties.value(FPART_PROP_EXT).toString();
    if (sExt.isEmpty()) {
        if (primaryMethod == HANDLE_METHOD_STORE) {
            sExt = QStringLiteral("bin");
        } else {
            sExt = QStringLiteral("dat");
        }
    }

    sFileName = QString("%1_%2.%3").arg(sFileName).arg(QString::number(pContext->nCurrentStreamIndex)).arg(sExt);

    result.mapProperties.insert(FPART_PROP_ORIGINALNAME, sFileName);
    result.mapProperties.insert(FPART_PROP_COMPRESSEDSIZE, stream.nFileSize);
    // Only claim an uncompressed size when the stream is stored verbatim; otherwise the true inflated
    // size is unknown here and reporting the on-disk (compressed) size is misleading.
    if (primaryMethod == HANDLE_METHOD_STORE) {
        result.mapProperties.insert(FPART_PROP_UNCOMPRESSEDSIZE, stream.nFileSize);
    }

    QMapIterator<FPART_PROP, QVariant> it(stream.mapProperties);
    while (it.hasNext()) {
        it.next();
        result.mapProperties.insert(it.key(), it.value());
    }

    return result;
}

bool XPDF::unpackCurrent(UNPACK_STATE *pState, QIODevice *pDevice, PDSTRUCT *pPdStruct)
{
    bool bResult = false;

    if (pState && pDevice && pState->pContext) {
        // Encrypted document we could not unlock: writing the raw (still-encrypted) stream would emit ciphertext
        // as if it were the extracted file. Refuse instead of producing garbage.
        if (isEncryptedButLocked()) {
            return false;
        }

        ARCHIVERECORD archiveRecord = infoCurrent(pState, pPdStruct);
        qint64 nMaxOutput = -1;
        if (!XBinary::getUnpackOutputLimit(pState->mapUnpackProperties, &nMaxOutput) || (archiveRecord.nStreamOffset < 0) || (archiveRecord.nStreamSize < 0) ||
            (archiveRecord.nStreamSize > (std::numeric_limits<qint32>::max)()) ||
            !XBinary::isUnpackOutputSizeAllowed(pState->mapUnpackProperties, archiveRecord.nStreamSize)) {
            return false;
        }

        // This override bypasses the base decode chain's per-entry gate;
        // account the member here. Produced bytes are charged either by
        // writeUnpackData (decrypted/chain branches) or by _writeDevice
        // through the budget threaded into decompressArchiveRecord.
        if (pState->spOutputBudget) {
            if (!pState->spOutputBudget->beginEntry(pState->nCurrentIndex, archiveRecord.mapProperties.value(FPART_PROP_ORIGINALNAME).toString())) {
                if (pState->spOutputBudget->isEnforcing()) {
                    XBinary::setPdStructErrorString(pPdStruct, tr("Unpacked output exceeds the configured limit"));
                    return false;
                }
                XBinary::OUTPUT_BUDGET::noteShadowRefusal(pState->spOutputBudget.data());
            }
        }

        const QString sFilterName = archiveRecord.mapProperties.value(FPART_PROP_FILTERNAME).toString();
        const QStringList listFilters = sFilterName.split(QLatin1Char(' '), Qt::SkipEmptyParts);

        // Is THIS stream actually encrypted? Streams follow /StmF (skip when /Identity); and the XMP /Metadata
        // stream is plaintext when /EncryptMetadata is false. Only then do we decrypt before decompressing.
        const bool bIsMetadataStream = (archiveRecord.mapProperties.value(FPART_PROP_SUBTYPE).toString() == QLatin1String("/Metadata"));
        const bool bStreamEncrypted = m_bDecryptReady && m_security.bStreamsEncrypted && !(bIsMetadataStream && !m_security.bEncryptMetadata);

        // Encrypted stream: decrypt the raw bytes with the object's key, then decompress the filters we can
        // (image codecs like DCTDecode/CCITT are left as-is -- the decrypted bytes ARE the extracted image).
        if (bStreamEncrypted && (archiveRecord.nStreamSize > 0)) {
            const quint64 nObjNum = static_cast<quint64>(archiveRecord.mapProperties.value(FPART_PROP_UID).toLongLong());
            const quint32 nGen = static_cast<quint32>(archiveRecord.mapProperties.value(FPART_PROP_GEN).toLongLong());
            QByteArray baDecrypted = decryptContent(read_array(archiveRecord.nStreamOffset, archiveRecord.nStreamSize), nObjNum, nGen);

            QByteArray baOut = baDecrypted;
            bool bAllDecodable = !listFilters.isEmpty();
            for (qint32 i = 0; i < listFilters.count(); ++i) {
                if (pdfFilterToHandleMethod(listFilters.at(i)) == HANDLE_METHOD_STORE) {
                    bAllDecodable = false;
                    break;
                }
            }
            if (bAllDecodable) {
                QByteArray baChain;
                if (!decompressPdfChain(baDecrypted, listFilters, &baChain, pPdStruct, nMaxOutput)) return false;
                baOut = baChain;
            }

            return XBinary::writeUnpackData(pState, pDevice, baOut, pPdStruct);
        }

        // Multi-filter cascade (e.g. [/ASCII85Decode /FlateDecode]): the single-method decompressor can't
        // undo a chain, so when every stage is decodable, apply the chain in-memory and write the result.
        if (listFilters.count() > 1) {
            bool bAllDecodable = true;
            for (qint32 i = 0; i < listFilters.count(); ++i) {
                if (pdfFilterToHandleMethod(listFilters.at(i)) == HANDLE_METHOD_STORE) {
                    bAllDecodable = false;
                    break;
                }
            }

            if (bAllDecodable && (archiveRecord.nStreamSize > 0)) {
                QByteArray baRaw = read_array(archiveRecord.nStreamOffset, archiveRecord.nStreamSize);
                QByteArray baDecoded;
                if (!decompressPdfChain(baRaw, listFilters, &baDecoded, pPdStruct, nMaxOutput)) return false;
                return XBinary::writeUnpackData(pState, pDevice, baDecoded, pPdStruct);
            }
        }

        XDecompress xDecompress;
        connect(&xDecompress, &XDecompress::errorMessage, this, &XBinary::errorMessage);
        connect(&xDecompress, &XDecompress::infoMessage, this, &XBinary::infoMessage);

        bResult = xDecompress.decompressArchiveRecord(archiveRecord, getDevice(), pDevice, pState->mapUnpackProperties, pPdStruct, pState->spOutputBudget);
    }

    return bResult;
}

bool XPDF::moveToNext(UNPACK_STATE *pState, PDSTRUCT *pPdStruct)
{
    Q_UNUSED(pPdStruct)

    if (!pState || !pState->pContext) {
        return false;
    }

    UNPACK_CONTEXT *pContext = static_cast<UNPACK_CONTEXT *>(pState->pContext);

    pContext->nCurrentStreamIndex++;
    pState->nCurrentIndex = pContext->nCurrentStreamIndex;

    // Report exhaustion so the generic folder-extract do-while terminates; returning true
    // unconditionally spun forever / wrote unbounded "file_N" once past the last stream.
    return (pContext->nCurrentStreamIndex < pContext->listStreams.count());
}

bool XPDF::finishUnpack(UNPACK_STATE *pState, PDSTRUCT *pPdStruct)
{
    Q_UNUSED(pPdStruct)

    if (!pState) {
        return false;
    }

    if (pState->pContext) {
        UNPACK_CONTEXT *pContext = static_cast<UNPACK_CONTEXT *>(pState->pContext);
        delete pContext;
        pState->pContext = nullptr;
    }

    pState->nCurrentIndex = 0;
    pState->nNumberOfRecords = 0;
    pState->nCurrentOffset = 0;

    return true;
}

QList<QString> XPDF::getSearchSignatures()
{
    QList<QString> listResult;

    listResult.append("'%PDF-'");

    return listResult;
}

XBinary *XPDF::createInstance(QIODevice *pDevice, bool bIsImage, XADDR nModuleAddress)
{
    Q_UNUSED(bIsImage)
    Q_UNUSED(nModuleAddress)

    return new XPDF(pDevice);
}

bool XPDF::handleInternalInfo(PDSTRUCT *pPdStruct)
{
    bool bResult = true;

    if (!isInternalInfoHandled()) {
        bResult = XBinary::handleInternalInfo(pPdStruct);

        if (bResult) {
            static_cast<XBinary::INTERNAL_INFO &>(m_internalInfo) = *static_cast<XBinary::INTERNAL_INFO *>(XBinary::getInternalInfo(pPdStruct));
            setIsInternalInfoHandled(true);
        }
    }

    return bResult;
}

void *XPDF::getInternalInfo(PDSTRUCT *pPdStruct)
{
    handleInternalInfo(pPdStruct);

    return &m_internalInfo;
}

void XPDF::setInternalInfo(void *pInternalInfo)
{
    if (pInternalInfo) {
        m_internalInfo = *static_cast<INTERNAL_INFO *>(pInternalInfo);
        XBinary::setInternalInfo(static_cast<XBinary::INTERNAL_INFO *>(&m_internalInfo));
        setIsInternalInfoHandled(true);
    } else {
        m_internalInfo = INTERNAL_INFO();
        XBinary::setInternalInfo(nullptr);
        setIsInternalInfoHandled(false);
    }
}
