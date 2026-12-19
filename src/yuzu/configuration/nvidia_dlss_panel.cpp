// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#ifdef EGLANTINE_STREAMLINE

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <QApplication>
#include <QByteArray>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QEvent>
#include <QEventLoop>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPlainTextEdit>
#include <QPointer>
#include <QProgressBar>
#include <QProgressDialog>
#include <QPushButton>
#include <QSslConfiguration>
#include <QSslSocket>
#include <QStringList>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <QWindow>
#include <QtConcurrent/QtConcurrentRun>
#include <fmt/format.h>
#include <zlib.h>

#include <qt_windows.h>
#include <winver.h>

#include "common/common_types.h"
#include "common/fs/fs_util.h"
#include "common/logging.h"
#include "video_core/vulkan_common/streamline.h"
#include "yuzu/configuration/nvidia_dlss_panel.h"

namespace {

namespace Streamline = Vulkan::Streamline;

constexpr const char* RELEASE_PAGE = "https://github.com/NVIDIA-RTX/Streamline/releases";
constexpr const char* RELEASE_VERSION = "2.14.16";
constexpr const char* ZIP_HOST = "https://github.com";
constexpr const char* ZIP_PATH =
    "/NVIDIA-RTX/Streamline/releases/download/v2.14.16/streamline-sdk-v2.14.16.zip";
constexpr const char* BIN_DIR = "bin/x64/";
constexpr const char* INTERPOSER_ENTRY = "bin/x64/sl.interposer.dll";
constexpr const char* MODEL_ENTRY = "bin/x64/nvngx_dlss.dll";
constexpr const char* STREAMLINE_LICENSE_ENTRY = "license.txt";
constexpr const char* DLSS_LICENSE_ENTRY = "bin/x64/nvngx_dlss.license.txt";

QString Tr(const char* text) {
    return QCoreApplication::translate("NvidiaDlssPanel", text);
}

u16 U16(const std::string& data, size_t at) {
    return static_cast<u16>(static_cast<u8>(data[at]) | static_cast<u8>(data[at + 1]) << 8);
}

u32 U32(const std::string& data, size_t at) {
    return static_cast<u32>(U16(data, at)) | static_cast<u32>(U16(data, at + 2)) << 16;
}

u64 U64(const std::string& data, size_t at) {
    return static_cast<u64>(U32(data, at)) | static_cast<u64>(U32(data, at + 4)) << 32;
}

struct ZipEntry {
    u16 method{};
    u32 crc{};
    u64 compressed{};
    u64 size{};
    u64 offset{};
};

constexpr u64 MAX_DIRECTORY = 8ULL << 20;
constexpr u64 MAX_LICENCE = 1ULL << 20;
constexpr u64 MAX_DLL = 128ULL << 20;
constexpr u64 MAX_ARCHIVE = 64ULL << 30;
static_assert(MAX_DLL <= (std::numeric_limits<uInt>::max)());

bool Fits(u64 offset, u64 length, u64 limit) {
    return length != 0 && offset < limit && length <= limit - offset;
}

bool TrustedUrl(const QByteArray& location) {
    if (location.size() > 16384 || !location.startsWith("https://") ||
        location.contains('\\') || location.contains('#') ||
        std::ranges::any_of(location, [](unsigned char c) { return c <= 32 || c >= 127; })) {
        return false;
    }
    const auto slash = location.indexOf('/', 8);
    if (slash <= 8) {
        return false;
    }
    const auto authority = location.mid(8, slash - 8);
    const auto url = QUrl::fromEncoded(location, QUrl::StrictMode);
    return (authority == "github.com" || authority == "objects.githubusercontent.com" ||
            authority == "release-assets.githubusercontent.com") &&
           url.isValid() && url.scheme() == QStringLiteral("https") &&
           url.authority() == QString::fromLatin1(authority);
}

// Only these two fields are shared with the GUI while a worker is running.
struct Transfer {
    std::atomic_bool stop{};
    std::atomic_int progress{};
};

/// Read selected members using bounded ranges. Each phase runs on a pool thread.
class RemoteZip {
public:
    explicit RemoteZip(Transfer& transfer_) : transfer{transfer_} {}

    bool Resolve() {
        canceled = false;
        error.clear();
        const u64 expected = zip_size;
        location = QByteArray{ZIP_HOST} + ZIP_PATH;
        for (int redirect = 0; redirect < 5; ++redirect) {
            QByteArray next;
            if (!Fetch(0, 1, &next)) {
                return false;
            }
            if (next.isEmpty()) {
                if (expected && zip_size != expected) {
                    error = "release archive changed";
                    return false;
                }
                return true;
            }
            location = next;
        }
        error = "too many redirects";
        return false;
    }

    bool Open(const std::vector<std::string>& wanted) {
        if (!Resolve()) {
            return false;
        }
        const u64 tail_start = zip_size > 65558 ? zip_size - 65558 : 0;
        const auto tail = Fetch(tail_start, zip_size - tail_start);
        if (!tail) {
            return false;
        }
        const size_t end = tail->rfind(std::string{"PK\x05\x06", 4});
        if (end == std::string::npos || end + 22 > tail->size() ||
            end + 22 + U16(*tail, end + 20) != tail->size() ||
            U16(*tail, end + 4) || U16(*tail, end + 6)) {
            error = "no zip directory";
            return false;
        }
        u64 directory_size = U32(*tail, end + 12);
        directory_offset = U32(*tail, end + 16);
        u64 limit = tail_start + end;
        if (directory_offset == 0xFFFFFFFF || directory_size == 0xFFFFFFFF) {
            if (end < 20 || U32(*tail, end - 20) != 0x07064b50) {
                error = "missing zip64 locator";
                return false;
            }
            const u64 record = U64(*tail, end - 12);
            if (!Fits(record, 56, limit - 20)) {
                error = "invalid zip64 offset";
                return false;
            }
            const auto zip64 = Fetch(record, 56);
            if (!zip64) {
                return false;
            }
            if (U32(*zip64, 0) != 0x06064b50 || U64(*zip64, 4) < 44 ||
                U32(*zip64, 16) || U32(*zip64, 20)) {
                error = "invalid zip64 directory";
                return false;
            }
            directory_size = U64(*zip64, 40);
            directory_offset = U64(*zip64, 48);
            limit = record;
        }
        if (directory_size > MAX_DIRECTORY || !Fits(directory_offset, directory_size, limit)) {
            error = "invalid zip directory size or offset";
            return false;
        }
        const auto directory = Fetch(directory_offset, directory_size);
        if (!directory) {
            return false;
        }
        for (size_t at = 0; at < directory->size();) {
            if (Stopped()) {
                return false;
            }
            if (at + 46 > directory->size() || U32(*directory, at) != 0x02014b50) {
                error = "bad zip directory";
                return false;
            }
            const u16 name_length = U16(*directory, at + 28);
            const u16 extra_length = U16(*directory, at + 30);
            const u16 comment_length = U16(*directory, at + 32);
            const size_t extra_end = at + 46 + name_length + extra_length;
            if (extra_end + comment_length > directory->size()) {
                error = "bad zip directory";
                return false;
            }
            const std::string name = directory->substr(at + 46, name_length);
            const size_t header = at;
            at = extra_end + comment_length;
            // Skip unrelated SDK contents, including very large sample files.
            const bool licence = name == STREAMLINE_LICENSE_ENTRY || name == DLSS_LICENSE_ENTRY;
            if (!licence && std::ranges::find(wanted, name) == wanted.end()) {
                continue;
            }
            ZipEntry entry{
                .method = U16(*directory, header + 10),
                .crc = U32(*directory, header + 16),
                .compressed = U32(*directory, header + 20),
                .size = U32(*directory, header + 24),
                .offset = U32(*directory, header + 42),
            };
            bool needs_zip64 = entry.offset == 0xFFFFFFFF;
            // Zip64 fields occur in this order only for overflowing values.
            for (size_t extra = extra_end - extra_length; extra + 4 <= extra_end;) {
                const u16 id = U16(*directory, extra);
                const size_t record_end = extra + 4 + U16(*directory, extra + 2);
                if (record_end > extra_end) {
                    error = "bad zip extra field";
                    return false;
                }
                if (id == 0x0001) {
                    size_t field = extra + 4;
                    for (u64* value : {&entry.size, &entry.compressed, &entry.offset}) {
                        if (*value == 0xFFFFFFFF) {
                            if (field + 8 > record_end) {
                                error = "short zip64 field";
                                return false;
                            }
                            *value = U64(*directory, field);
                            field += 8;
                        }
                    }
                    needs_zip64 = false;
                    break;
                }
                extra = record_end;
            }
            const u64 cap = licence ? MAX_LICENCE : MAX_DLL;
            if (needs_zip64 || !entry.size || entry.size > cap || !entry.compressed ||
                entry.compressed > cap || !Fits(entry.offset, 30, directory_offset) ||
                (U16(*directory, header + 8) & 1) ||
                (entry.method != 0 && entry.method != 8) ||
                (entry.method == 0 && entry.size != entry.compressed) ||
                !entries.emplace(name, entry).second) {
                error = "invalid or duplicate zip entry: " + name;
                return false;
            }
        }
        return true;
    }

    const ZipEntry* Find(const std::string& name) const {
        const auto it = entries.find(name);
        return it == entries.end() ? nullptr : &it->second;
    }

    std::optional<std::string> Read(const std::string& name, u64 done = 0, u64 total = 0) {
        const auto* member = Find(name);
        if (!member) {
            error = name + " is missing in the release";
            return std::nullopt;
        }
        const auto& entry = *member;
        const auto header = Fetch(entry.offset, 30);
        if (!header) {
            return std::nullopt;
        }
        const u64 header_size = 30ULL + U16(*header, 26) + U16(*header, 28);
        if (U32(*header, 0) != 0x04034b50 || (U16(*header, 6) & 1) ||
            U16(*header, 8) != entry.method || U16(*header, 26) != name.size() ||
            !Fits(entry.offset, header_size, directory_offset) ||
            !Fits(entry.offset + header_size, entry.compressed, directory_offset)) {
            error = "bad zip entry";
            return std::nullopt;
        }
        const auto local_name = Fetch(entry.offset + 30, name.size());
        if (!local_name || *local_name != name) {
            error = "zip entry name mismatch";
            return std::nullopt;
        }
        auto data = Fetch(entry.offset + header_size, entry.compressed, nullptr, done, total);
        if (!data || Stopped()) {
            return std::nullopt;
        }
        if (data->size() != entry.compressed) {
            error = "incorrect compressed size";
            return std::nullopt;
        }
        std::string out;
        if (entry.method == 0) {
            out = std::move(*data);
        } else {
            out.resize(static_cast<size_t>(entry.size));
            z_stream stream{};
            if (inflateInit2(&stream, -MAX_WBITS) != Z_OK) {
                error = "zlib";
                return std::nullopt;
            }
            stream.next_in = reinterpret_cast<Bytef*>(data->data());
            stream.avail_in = static_cast<uInt>(data->size());
            stream.next_out = reinterpret_cast<Bytef*>(out.data());
            stream.avail_out = static_cast<uInt>(out.size());
            const int result = inflate(&stream, Z_FINISH);
            inflateEnd(&stream);
            if (result != Z_STREAM_END || stream.total_in != entry.compressed ||
                stream.total_out != entry.size) {
                error = "could not unpack";
                return std::nullopt;
            }
        }
        if (Stopped()) {
            return std::nullopt;
        }
        const uLong crc = crc32(0L, reinterpret_cast<const Bytef*>(out.data()),
                                static_cast<uInt>(out.size()));
        if (out.size() != entry.size || crc != entry.crc) {
            error = "damaged download (checksum)";
            return std::nullopt;
        }
        return out;
    }

    std::string error;

private:
    bool Stopped() {
        canceled = canceled || transfer.stop.load();
        return canceled;
    }

    std::optional<std::string> Fetch(u64 offset, u64 count, QByteArray* redirect = nullptr,
                                     u64 done = 0, u64 total = 0) {
        if (Stopped()) {
            return std::nullopt;
        }
        if (!TrustedUrl(location) || count > MAX_DLL ||
            !Fits(offset, count, redirect ? MAX_ARCHIVE : zip_size)) {
            error = "invalid download address or range";
            return std::nullopt;
        }
#if QT_CONFIG(ssl)
        if (!QSslSocket::supportsSsl()) {
            error = "TLS unavailable";
            return std::nullopt;
        }
        QNetworkRequest request{QUrl::fromEncoded(location, QUrl::StrictMode)};
        auto tls = request.sslConfiguration();
        tls.setPeerVerifyMode(QSslSocket::VerifyPeer);
        tls.setProtocol(QSsl::TlsV1_2OrLater);
        request.setSslConfiguration(tls);
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                             QNetworkRequest::ManualRedirectPolicy);
        request.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);
        request.setRawHeader("User-Agent", "Headchii");
        request.setRawHeader("Accept-Encoding", "identity");
        const auto range = QByteArray::number(offset) + '-' + QByteArray::number(offset + count - 1);
        request.setRawHeader("Range", "bytes=" + range);

        // Never let a redirect body or a server ignoring Range become the archive buffer.
        QNetworkAccessManager network;
        QEventLoop loop;
        QTimer poll;
        QTimer deadline;
        deadline.setSingleShot(true);
        std::string body;
        bool validated = false;
        auto* reply = network.get(request);
        reply->setReadBufferSize(64 * 1024);
        const auto stop = [&](std::string reason) {
            error = std::move(reason);
            loop.quit();
        };
        const auto headers = [&] {
            if (!error.empty() || validated || (redirect && !redirect->isEmpty())) {
                return;
            }
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            if (!reply->attribute(QNetworkRequest::ConnectionEncryptedAttribute).toBool()) {
                stop("secure download failed");
                return;
            }
            if (redirect && (status == 301 || status == 302 || status == 303 || status == 307 ||
                             status == 308)) {
                const auto next = reply->rawHeader("Location");
                if (!TrustedUrl(next)) {
                    stop("untrusted release redirect");
                    return;
                }
                *redirect = next;
                loop.quit();
                return;
            }
            if (status != 206) {
                stop(fmt::format("HTTP {}", status));
                return;
            }
            const auto content = reply->rawHeader("Content-Range");
            const auto prefix = "bytes " + range + '/';
            bool ok = false;
            const auto size = content.mid(prefix.size()).toULongLong(&ok);
            if (!ok || !size || size > MAX_ARCHIVE || content != prefix + QByteArray::number(size) ||
                (!redirect && size != zip_size) || !Fits(offset, count, size) ||
                (reply->hasRawHeader("Content-Length") &&
                 reply->rawHeader("Content-Length") != QByteArray::number(count)) ||
                (reply->hasRawHeader("Content-Encoding") &&
                 reply->rawHeader("Content-Encoding").toLower() != "identity")) {
                stop("invalid HTTP range response");
                return;
            }
            zip_size = size;
            validated = true;
        };
        const auto drain = [&] {
            headers();
            while (validated && error.empty() && reply->bytesAvailable() > 0) {
                if (Stopped()) {
                    loop.quit();
                    return;
                }
                const auto available = static_cast<u64>(reply->bytesAvailable());
                if (available > count - body.size()) {
                    stop("oversized HTTP range response");
                    return;
                }
                const auto chunk = reply->read(64 * 1024);
                if (chunk.isEmpty() || static_cast<u64>(chunk.size()) > count - body.size()) {
                    stop("invalid HTTP range body");
                    return;
                }
                try {
                    if (body.empty()) {
                        body.reserve(static_cast<size_t>(count));
                    }
                    body.append(chunk.constData(), static_cast<size_t>(chunk.size()));
                } catch (const std::bad_alloc&) {
                    stop("insufficient memory for download");
                    return;
                }
                if (total) {
                    transfer.progress = static_cast<int>((done + body.size()) * 1000 / total);
                }
            }
        };
        QObject::connect(reply, &QNetworkReply::sslErrors, &loop,
                         [&] { stop("TLS verification failed"); });
        QObject::connect(reply, &QNetworkReply::metaDataChanged, &loop, headers);
        QObject::connect(reply, &QNetworkReply::readyRead, &loop, drain);
        QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
        QObject::connect(&poll, &QTimer::timeout, &loop, [&] {
            if (Stopped()) {
                loop.quit();
            }
        });
        QObject::connect(&deadline, &QTimer::timeout, &loop, [&] { stop("download timed out"); });
        poll.start(50);
        deadline.start(total ? 300000 : 30000);
        if (!reply->isFinished() && !Stopped()) {
            loop.exec();
        }
        reply->disconnect(&loop);
        if (Stopped() || !error.empty() || (redirect && !redirect->isEmpty())) {
            reply->abort();
            if (!canceled && error.empty()) {
                return std::string{};
            }
            return std::nullopt;
        }
        if (!reply->isFinished() || reply->error() != QNetworkReply::NoError) {
            reply->abort();
            error = "network request failed";
            return std::nullopt;
        }
        drain();
        if (Stopped() || !error.empty()) {
            return std::nullopt;
        }
        if (!validated || body.size() != count) {
            error = "incomplete HTTP range response";
            return std::nullopt;
        }
        return body;
#else
        error = "TLS unavailable";
        return std::nullopt;
#endif
    }

    Transfer& transfer;
    bool canceled{};
    QByteArray location;
    u64 zip_size{};
    u64 directory_offset{};
    std::map<std::string, ZipEntry> entries;
};

QString Named(const QString& name, const std::string& version) {
    return version.empty() ? name : QStringLiteral("%1 %2").arg(name, QString::fromStdString(version));
}

QString PathText(const std::filesystem::path& path) {
    return QString::fromStdWString(path.wstring());
}

// Match the release triplet for Streamline. The model uses its own version numbering,
// with the same minimum as Streamline's NVIDIA app model search.
bool ExpectedVersion(const std::filesystem::path& path, bool model) {
    constexpr u32 MIN_DLSS_MAJOR = 310;
    DWORD handle{};
    const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &handle);
    if (!size || size > (1U << 20)) {
        return false;
    }
    std::vector<u8> data(size);
    VS_FIXEDFILEINFO* info{};
    UINT length{};
    if (!GetFileVersionInfoW(path.c_str(), 0, size, data.data()) ||
        !VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &length) || !info ||
        length < sizeof(*info) || info->dwSignature != VS_FFI_SIGNATURE) {
        return false;
    }
    const auto major = HIWORD(info->dwFileVersionMS);
    return model ? major >= MIN_DLSS_MAJOR
                 : fmt::format("{}.{}.{}", major, LOWORD(info->dwFileVersionMS),
                               HIWORD(info->dwFileVersionLS)) == RELEASE_VERSION;
}

// A canceled worker may outlive Download(). It owns its buffers and temporary files,
// never the panel, progress dialog or references to the caller's stack.
struct DownloadJob {
    Transfer transfer;
    RemoteZip zip{transfer};
    std::filesystem::path folder;
    std::vector<std::string> wanted;
    std::vector<std::pair<std::string, const char*>> texts;
    std::string licences;
    std::string error;
    std::unique_ptr<QTemporaryDir> staging;
    std::vector<std::filesystem::path> targets;

    bool Prepare() {
        if (!zip.Open(wanted)) {
            error = zip.error;
            return false;
        }
        for (const auto& [title, entry_name] : texts) {
            const auto text = zip.Read(entry_name);
            if (!text || text->empty()) {
                error = "could not retrieve NVIDIA's licence text";
                return false;
            }
            licences += fmt::format("==== {} ====\n\n{}\n\n", title, *text);
        }
        return true;
    }

    bool Stage() {
        u64 total = 0;
        for (const auto& name : wanted) {
            const auto* entry = zip.Find(name);
            if (!entry) {
                error = name + " is missing or empty in the release";
                return false;
            }
            // At most four entries, each capped at MAX_DLL in Open().
            total += entry->compressed;
        }
        // The URL used for the licences may have expired while the user read them.
        if (!zip.Resolve() || transfer.stop) {
            error = zip.error;
            return false;
        }
        std::error_code ec;
        std::filesystem::create_directories(folder, ec);
        if (ec) {
            error = "could not create " + Common::FS::PathToUTF8String(folder);
            return false;
        }
        staging = std::make_unique<QTemporaryDir>(
            QDir::fromNativeSeparators(PathText(folder / L"dlss-XXXXXX")));
        if (!staging->isValid()) {
            error = "could not create a temporary folder in " + Common::FS::PathToUTF8String(folder);
            return false;
        }
        const std::filesystem::path staged{staging->path().toStdWString()};
        u64 done = 0;
        for (const auto& name : wanted) {
            const auto contents = zip.Read(name, done, total);
            if (!contents || transfer.stop) {
                error = zip.error;
                return false;
            }
            done += zip.Find(name)->compressed;
            const auto target = folder / std::filesystem::path{name}.filename();
            const auto partial = staged / target.filename();
            std::ofstream file(partial, std::ios::binary | std::ios::trunc);
            file.write(contents->data(), static_cast<std::streamsize>(contents->size()));
            file.close();
            if (!file) {
                error = "could not write " + Common::FS::PathToUTF8String(partial);
                return false;
            }
            if (transfer.stop) {
                return false;
            }
            const bool model = name == MODEL_ENTRY;
            const bool signed_ok = model ? Streamline::IsSignedByNvidia(partial)
                                         : Streamline::IsStreamlineModule(partial);
            if (!signed_ok) {
                error = Common::FS::PathToUTF8String(target.filename()) + " is not signed by NVIDIA";
                return false;
            }
            if (transfer.stop || !ExpectedVersion(partial, model)) {
                error = "unexpected version of " + Common::FS::PathToUTF8String(target.filename());
                return false;
            }
            targets.push_back(target);
        }
        return !transfer.stop;
    }
};

// Dialogs are stack-owned. A transient window keeps them over Settings without
// giving the panel ownership of a stack object during a nested event loop.
class DownloadSession final : public QObject {
public:
    explicit DownloadSession(NvidiaDlssPanel* panel) : self{panel} {
        panel->installEventFilter(this);
        connect(panel, &QObject::destroyed, this, &DownloadSession::Stop);
        connect(qApp, &QCoreApplication::aboutToQuit, this, &DownloadSession::Stop);
    }

    bool Active() const {
        return self && !stopped && !QCoreApplication::closingDown();
    }

    void Refresh() const {
        if (Active()) {
            self->Refresh();
        }
    }

    int Exec(QDialog& dialog) {
        if (!Attach(dialog)) {
            return QDialog::Rejected;
        }
        const int result = dialog.exec();
        current = nullptr;
        return Active() ? result : QDialog::Rejected;
    }

    void Message(QMessageBox::Icon icon, const QString& text) {
        if (Active()) {
            QMessageBox message(icon, Tr("NVIDIA DLSS"), QString{}, QMessageBox::Ok);
            message.setTextFormat(Qt::PlainText);
            message.setText(text);
            Exec(message);
        }
    }

    bool Run(QProgressDialog& progress, const std::shared_ptr<DownloadJob>& job, bool prepare) {
        if (!Attach(progress)) {
            return false;
        }
        progress.setWindowTitle(Tr("NVIDIA DLSS"));
        progress.setWindowModality(Qt::WindowModal);
        progress.setMinimumDuration(0);
        progress.setAutoReset(false);
        progress.setAutoClose(false);
        QEventLoop loop;
        QFutureWatcher<bool> watcher;
        QTimer timer;
        QProgressBar* bar = nullptr;
        if (!prepare) {
            // QProgressDialog::setValue pumps events for modal dialogs. Update the
            // bar directly so that a tick cannot recursively dispatch teardown.
            bar = new QProgressBar(&progress);
            bar->setRange(0, 1000);
            progress.setBar(bar);
            bar->setValue(0);
            connect(&timer, &QTimer::timeout, &loop, [bar, job] {
                bar->setValue(job->transfer.progress.load());
            });
            timer.start(50);
        }
        bool finished = false;
        connect(&watcher, &QFutureWatcher<bool>::finished, &loop, [&] {
            finished = true;
            loop.quit();
        });
        const auto cancel = [&] {
            job->transfer.stop = true;
            loop.quit();
        };
        connect(&progress, &QProgressDialog::canceled, &loop, cancel);
        connect(&progress, &QDialog::finished, &loop, cancel);
        progress.show();
        if (Active() && progress.isVisible() && !job->transfer.stop) {
            watcher.setFuture(QtConcurrent::run([job, prepare] {
                try {
                    return prepare ? job->Prepare() : job->Stage();
                } catch (const std::exception&) {
                    job->error = "could not prepare NVIDIA's files";
                    return false;
                }
            }));
            if (!finished && Active() && !job->transfer.stop) {
                waiting = &loop;
                loop.exec();
                waiting = nullptr;
            }
        }
        timer.stop();
        if (finished && Active() && !job->transfer.stop && !progress.wasCanceled()) {
            // Drain any Cancel click, Escape key, or teardown queued behind watcher::finished
            // before leaving the modal dialog and committing staged files.
            QCoreApplication::processEvents();
        }
        current = nullptr;
        if (!finished || !Active() || job->transfer.stop || progress.wasCanceled()) {
            job->transfer.stop = true;
            return false;
        }
        if (!watcher.result()) {
            return false;
        }
        if (bar) {
            bar->setValue(1000);
        }
        return Active() && !progress.wasCanceled() && !job->transfer.stop;
    }

private:
    bool Attach(QDialog& dialog) {
        if (!Active()) {
            return false;
        }
        current = &dialog;
        dialog.setAttribute(Qt::WA_QuitOnClose, false);
        dialog.winId();
        if (Active() && dialog.windowHandle()) {
            dialog.windowHandle()->setTransientParent(self->window()->windowHandle());
        }
        return Active();
    }

    void Stop() {
        if (!stopped) {
            stopped = true;
            if (waiting) {
                waiting->quit();
            }
            if (current) {
                current->reject();
            }
        }
    }

    bool eventFilter(QObject*, QEvent* event) override {
        if (event->type() == QEvent::Hide) {
            Stop();
        }
        return false;
    }

    QPointer<NvidiaDlssPanel> self;
    QPointer<QDialog> current;
    QPointer<QEventLoop> waiting;
    bool stopped{};
};

} // Anonymous namespace

NvidiaDlssPanel::NvidiaDlssPanel(QWidget* parent) : QWidget(parent) {
    QVBoxLayout* layout = new QVBoxLayout(this);
    layout->setContentsMargins(24, 0, 0, 8);
    layout->setSpacing(6);

    QHBoxLayout* status_row = new QHBoxLayout;
    status_row->setSpacing(8);
    icon_label = new QLabel(this);
    icon_label->setTextFormat(Qt::RichText);
    icon_label->setAlignment(Qt::AlignTop | Qt::AlignHCenter);
    icon_label->setFixedWidth(16);
    status_label = new QLabel(this);
    status_label->setTextFormat(Qt::RichText);
    status_label->setWordWrap(true);
    status_row->addWidget(icon_label);
    status_row->addWidget(status_label, 1);

    QHBoxLayout* button_row = new QHBoxLayout;
    button_row->setContentsMargins(24, 0, 0, 0);
    download_button = new QPushButton(this);
    folder_button = new QPushButton(Tr("Open Folder"), this);
    QLabel* about = new QLabel(
        QStringLiteral("<a href=\"%1\">%2</a>").arg(QString::fromLatin1(RELEASE_PAGE),
                                                   Tr("Where do these files come from?")),
        this);
    about->setOpenExternalLinks(true);
    about->setToolTip(Tr("NVIDIA's Streamline releases on GitHub. The files are in bin\\x64 of "
                         "the release zip."));
    button_row->addWidget(download_button);
    button_row->addWidget(folder_button);
    button_row->addStretch(1);
    button_row->addWidget(about);

    layout->addLayout(status_row);
    layout->addLayout(button_row);

    connect(download_button, &QPushButton::clicked, this, [this] { Download(); });
    connect(folder_button, &QPushButton::clicked, this, [] {
        const std::filesystem::path folder = Streamline::EffectiveFolder();
        std::error_code ec;
        std::filesystem::create_directories(folder, ec);
        if (ec) {
            LOG_ERROR(Frontend, "Could not create NVIDIA DLSS folder: {}", ec.message());
            return;
        }
        QDesktopServices::openUrl(QUrl::fromLocalFile(PathText(folder)));
    });
}

void NvidiaDlssPanel::showEvent(QShowEvent* event) {
    // Check signatures only when the panel is shown.
    Refresh();
    QWidget::showEvent(event);
}

void NvidiaDlssPanel::Refresh() {
    const Streamline::DlssFiles files = Streamline::FindDlssFiles();
    const bool ready = files.HasStreamline() && files.HasModel();
    const QString dlss = !files.model.empty()
                             ? Named(QStringLiteral("DLSS"), files.model_version)
                             : Tr("%1 from the NVIDIA app")
                                   .arg(Named(QStringLiteral("DLSS"), files.app_model_version));

    QString status;
    QString button;
    if (ready) {
        status =
            Tr("<b>Ready.</b> Found %1 and %2.<br>DLSS and the settings below apply only "
               "when a game uses its own DLSS. While DLSS runs, the status bar shows DLSS, "
               "its mode and its preset.")
                .arg(Named(QStringLiteral("NVIDIA Streamline"), files.interposer_version), dlss);
    } else {
        QStringList needed;
        for (const auto& name : files.dlss_missing) {
            needed << QString::fromStdString(name);
        }
        if (!files.HasModel()) {
            needed << QStringLiteral("nvngx_dlss.dll");
        }
        if (!needed.isEmpty()) {
            status = Tr("<b>Local installation incomplete.</b> Missing or invalid files include %1.")
                         .arg(needed.join(QStringLiteral(", ")));
        }
        if (files.dlss_mixed) {
            if (!status.isEmpty()) {
                status += QLatin1Char(' ');
            }
            status += Tr("<b>Version mismatch.</b> The Streamline loader and plugins must be "
                         "from one release.");
        }
        if (!files.interposer.empty() && files.HasModel() && !files.dlss_mixed) {
            status += Tr(" Found %1. DLSS may already work with plugins from the NVIDIA app. "
                         "Check the status bar while playing.").arg(dlss);
        } else if (files.HasModel()) {
            status += Tr(" Found %1.").arg(dlss);
        }
        status += Tr(" If DLSS is unavailable, games use AMD FSR 3.1.");
        button = files.HasStreamline() && files.folder == Streamline::UserFolder()
                     ? Tr("Download from NVIDIA (31 MB)")
                     : Tr("Download from NVIDIA");
    }
    icon_label->setText(ready ? QStringLiteral("<span style=\"color:#2ea043\">&#10004;</span>")
                              : QStringLiteral("<span style=\"color:#d29922\">&#9888;</span>"));
    status_label->setText(status);
    status_label->setToolTip(Tr("Folder: %1").arg(PathText(files.folder)));
    download_button->setText(button);
    download_button->setVisible(!ready);
}

void NvidiaDlssPanel::Download() {
    DownloadSession session(this);
    const std::filesystem::path folder = Streamline::UserFolder();
    Streamline::DlssFiles files = Streamline::FindDlssFiles();
    if (files.HasStreamline() && files.HasModel()) {
        session.Refresh();
        return;
    }
    std::error_code ec;
    if (files.folder != folder && !std::filesystem::equivalent(files.folder, folder, ec)) {
        const wchar_t* const override_dir = _wgetenv(L"EDEN_STREAMLINE_DIR");
        if (override_dir && files.folder == std::filesystem::path{override_dir}) {
            session.Message(QMessageBox::Warning,
                            Tr("EDEN_STREAMLINE_DIR selects %1 ahead of the user folder. "
                               "Repair that folder or clear the override and restart Headchii "
                               "before downloading.")
                                .arg(PathText(files.folder)));
            session.Refresh();
            return;
        }
        // A new loader in the user folder will take precedence over the executable's folder.
        // Plan the whole installation there, including a model if the old one would be hidden.
        files = Streamline::FindDlssFiles(true);
    }
    std::vector<std::string> wanted;
    if (!files.HasStreamline()) {
        wanted.emplace_back(INTERPOSER_ENTRY);
        for (const char* name : Streamline::DlssPluginFiles()) {
            wanted.push_back(BIN_DIR + std::string{name});
        }
    }
    if (!files.HasModel()) {
        wanted.emplace_back(MODEL_ENTRY);
    }
    if (wanted.empty()) {
        session.Refresh();
        return;
    }
    const auto fail = [&session](const std::string& error) {
        LOG_ERROR(Frontend, "NVIDIA DLSS download failed: {}", error);
        session.Message(QMessageBox::Warning, Tr("Could not download NVIDIA's files: %1")
                                                  .arg(QString::fromStdString(error)));
        session.Refresh();
    };

    if (!Streamline::CanInstallDlss()) {
        session.Message(QMessageBox::Warning,
                        Tr("DLSS files are in use. Save your settings with OK, restart Headchii "
                           "and retry the download before starting a game."));
        return;
    }

    const auto job = std::make_shared<DownloadJob>();
    job->folder = folder;
    job->wanted = wanted;
    job->texts.emplace_back(Tr("NVIDIA Streamline").toStdString(), STREAMLINE_LICENSE_ENTRY);
    if (std::ranges::find(wanted, MODEL_ENTRY) != wanted.end()) {
        job->texts.emplace_back(Tr("NVIDIA DLSS").toStdString(), DLSS_LICENSE_ENTRY);
    }
    const auto run = [&](QProgressDialog& progress, bool prepare) {
        if (session.Run(progress, job, prepare)) {
            return true;
        }
        progress.close();
        if (session.Active()) {
            if (job->transfer.stop) {
                session.Refresh();
            } else {
                fail(job->error);
            }
        }
        return false;
    };
    {
        QProgressDialog busy(Tr("Contacting NVIDIA's download..."), Tr("Cancel"), 0, 0);
        if (!run(busy, true)) {
            return;
        }
        busy.close();
    }
    if (!session.Active()) {
        return;
    }

    QStringList names;
    for (const std::string& entry : wanted) {
        names << QString::fromStdString(
            Common::FS::PathToUTF8String(std::filesystem::path{entry}.filename()));
    }
    QDialog dialog;
    dialog.setWindowTitle(Tr("Download NVIDIA DLSS"));
    QVBoxLayout* layout = new QVBoxLayout(&dialog);
    QLabel* intro = new QLabel(
        Tr("Headchii will download %1 from NVIDIA's Streamline %2 release on GitHub into %3.<br>"
           "These files are NVIDIA's, under NVIDIA's licence terms below.")
            .arg(names.join(QStringLiteral(", ")), QString::fromLatin1(RELEASE_VERSION),
                 PathText(folder).toHtmlEscaped()),
        &dialog);
    intro->setWordWrap(true);
    QPlainTextEdit* licence_text =
        new QPlainTextEdit(QString::fromStdString(job->licences), &dialog);
    licence_text->setReadOnly(true);
    licence_text->setMinimumSize(640, 380);
    QDialogButtonBox* buttons = new QDialogButtonBox(&dialog);
    buttons->addButton(Tr("Accept and Download"), QDialogButtonBox::AcceptRole);
    buttons->addButton(QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(intro);
    layout->addWidget(licence_text, 1);
    layout->addWidget(buttons);
    if (session.Exec(dialog) != QDialog::Accepted) {
        session.Refresh();
        return;
    }

    {
        QProgressDialog progress(Tr("Downloading NVIDIA's DLSS files..."), Tr("Cancel"), 0, 1000);
        if (!run(progress, false)) {
            return;
        }
        progress.close();
    }
    if (!session.Active() || job->transfer.stop) {
        return;
    }
    QTemporaryDir& staging = *job->staging;
    const std::filesystem::path staged{staging.path().toStdWString()};
    const auto& targets = job->targets;
    ec.clear();

    bool keep_staging{};
    const auto error = Streamline::InstallDlss(staged, targets, keep_staging);
    if (!error.empty()) {
        if (keep_staging) {
            staging.setAutoRemove(false);
        }
        fail(error);
        return;
    }
    for (const auto& target : targets) {
        LOG_INFO(Frontend, "Downloaded {} from NVIDIA's Streamline {} release",
                 Common::FS::PathToUTF8String(target), RELEASE_VERSION);
    }
    session.Refresh();
    session.Message(QMessageBox::Information,
                    Tr("DLSS files installed. To use DLSS in supported games, enable NVIDIA DLSS "
                       "and click OK to save your settings before starting the next game."));
}

#endif
