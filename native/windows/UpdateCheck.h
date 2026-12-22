// SPDX-License-Identifier: GPL-2.0-or-later
// Asks GitHub for the newest release and compares it with this version. It only tells; the
// download page opens in the browser.
#pragma once
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QVersionNumber>
#include <functional>
#include <optional>

inline constexpr char releasesPage[] = "https://github.com/Steinkoloss/ps3-xmb/releases/latest";

class UpdateCheck {
public:
    // error is empty when GitHub answered; version is set when it has a newer one.
    struct Result { QString error; std::optional<QString> version; };

    explicit UpdateCheck(QString current) : current_(std::move(current)) {}
    void start(std::function<void(const Result&)> done) {
        if (busy_) return;
        busy_ = true;
        QNetworkRequest request(QUrl("https://api.github.com/repos/Steinkoloss/ps3-xmb/releases/latest"));
        request.setHeader(QNetworkRequest::UserAgentHeader, "ps3-xmb/" + current_);   // GitHub refuses requests without one
        request.setRawHeader("Accept", "application/vnd.github+json");
        request.setTransferTimeout(20000);
        auto* reply = network_.get(request);
        QObject::connect(reply, &QNetworkReply::finished, reply, [this, reply, done = std::move(done)] {
            busy_ = false;
            reply->deleteLater();
            done(reply->error() == QNetworkReply::NoError ? read(reply->readAll(), current_) : Result{reply->errorString(), {}});
        });
    }
    static Result read(const QByteArray& json, const QString& current) {
        const auto release = QJsonDocument::fromJson(json).object();
        QString tag = release["tag_name"].toString();
        if (tag.startsWith('v')) tag.remove(0, 1);
        const auto newest = QVersionNumber::fromString(tag);
        if (newest.isNull()) return {"GitHub sent no version number", {}};
        // The Windows installer is attached a few minutes after the release appears.
        bool installer = false;
        for (const auto& asset : release["assets"].toArray()) installer |= asset.toObject()["name"].toString() == "PS3-XMB-Setup.exe";
        if (installer && newest > QVersionNumber::fromString(current)) return {{}, tag};
        return {};
    }
private:
    QString current_;
    QNetworkAccessManager network_;
    bool busy_ = false;
};
