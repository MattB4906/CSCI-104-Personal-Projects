#include "engine/UrlCommand.h"

#include <QUrlQuery>

namespace wakedeck {

std::optional<UrlAction> parseUrlAction(const QString& text) {
    const QString trimmed = text.trimmed();
    if (trimmed.compare(QStringLiteral("connect"), Qt::CaseInsensitive) == 0) return UrlAction::Connect;
    if (trimmed.compare(QStringLiteral("check"), Qt::CaseInsensitive) == 0) return UrlAction::Check;
    if (trimmed.compare(QStringLiteral("wake"), Qt::CaseInsensitive) == 0) return UrlAction::Wake;
    if (trimmed.compare(QStringLiteral("open"), Qt::CaseInsensitive) == 0) return UrlAction::Open;
    return std::nullopt;
}

QString urlActionName(UrlAction action) {
    switch (action) {
    case UrlAction::Connect: return QStringLiteral("connect");
    case UrlAction::Check: return QStringLiteral("check");
    case UrlAction::Wake: return QStringLiteral("wake");
    case UrlAction::Open: break;
    }
    return QStringLiteral("open");
}

std::optional<UrlCommand> parseWakeDeckUrl(const QUrl& url, QString* error) {
    if (!url.isValid()) {
        if (error) *error = QStringLiteral("Invalid URL");
        return std::nullopt;
    }

    if (url.scheme().compare(QStringLiteral("wakedeck"), Qt::CaseInsensitive) != 0) {
        if (error) *error = QStringLiteral("Unsupported URL scheme \"%1\" (expected wakedeck:)").arg(url.scheme());
        return std::nullopt;
    }

    QString actionStr;
    QString pathStr;

    if (!url.host().isEmpty()) {
        actionStr = url.host();
        pathStr = url.path();
    } else {
        pathStr = url.path();
        while (pathStr.startsWith('/')) pathStr.remove(0, 1);
        const int slash = pathStr.indexOf('/');
        if (slash >= 0) {
            actionStr = pathStr.left(slash);
            pathStr = pathStr.mid(slash);
        } else {
            actionStr = pathStr;
            pathStr.clear();
        }
    }

    const std::optional<UrlAction> action = parseUrlAction(actionStr);
    if (!action) {
        if (error) *error = QStringLiteral("Unknown action \"%1\" in URL").arg(actionStr);
        return std::nullopt;
    }

    while (pathStr.startsWith('/')) pathStr.remove(0, 1);
    while (pathStr.endsWith('/')) pathStr.chop(1);

    if (pathStr.contains('/')) {
        if (error) *error = QStringLiteral("Extra path segments in URL");
        return std::nullopt;
    }

    QString profile;
    if (!pathStr.isEmpty()) {
        profile = QUrl::fromPercentEncoding(pathStr.toUtf8()).trimmed();
    }

    const QUrlQuery query(url);
    const QString queryProfile = query.queryItemValue(QStringLiteral("profile"), QUrl::FullyDecoded).trimmed();

    if (profile.isEmpty() && !queryProfile.isEmpty()) {
        profile = queryProfile;
    }

    if (profile.isEmpty()) {
        if (error) *error = QStringLiteral("Missing or empty computer name in URL");
        return std::nullopt;
    }

    return UrlCommand{*action, profile};
}

QUrl formatWakeDeckUrl(UrlAction action, const QString& profileName) {
    const QString name = profileName.trimmed();
    const QString encoded = QString::fromLatin1(QUrl::toPercentEncoding(name));  // everything but A-Z a-z 0-9 - . _ ~
    QUrl url;
    url.setScheme(QStringLiteral("wakedeck"));
    url.setHost(urlActionName(action));
    // The parser splits the path at '/' and decodes it twice (QUrl::path(),
    // then fromPercentEncoding), so a name with '/' or '%' goes into the query,
    // which it decodes once.
    if (!name.contains(QLatin1Char('/')) && !name.contains(QLatin1Char('%'))) {
        url.setPath(QLatin1Char('/') + encoded, QUrl::StrictMode);
    } else {
        url.setQuery(QStringLiteral("profile=") + encoded, QUrl::StrictMode);
    }
    return url;
}

}  // namespace wakedeck
