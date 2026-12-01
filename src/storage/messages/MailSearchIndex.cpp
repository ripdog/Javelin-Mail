#include "jmap/cache/MailSearchIndex.h"

#include "jmap/cache/MailVault.h"

#include <QDir>
#include <QFileInfo>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QStringList>
#include <QUuid>

namespace javelin::jmap::cache
{
    namespace
    {
        [[nodiscard]] DatabaseError error(const QString& operation, const QString& detail)
        {
            return {.code = DatabaseErrorCode::QueryFailed,
                    .message = operation + QStringLiteral(": ") + detail};
        }

        class IndexConnection final
        {
          public:
            explicit IndexConnection(const QString& path, const bool readOnly)
                : m_name(QStringLiteral("mail-search-%1")
                             .arg(QUuid::createUuid().toString(QUuid::WithoutBraces)))
            {
                if (!readOnly)
                    QDir{}.mkpath(QFileInfo(path).absolutePath());
                m_database = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_name);
                if (readOnly)
                    m_database.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
                m_database.setDatabaseName(path);
                if (!m_database.open())
                {
                    m_error = error(QStringLiteral("Open mail search index"),
                                    m_database.lastError().text());
                    return;
                }
                QSqlQuery query{m_database};
                const QStringList statements = readOnly
                                                   ? QStringList{
                                                         QStringLiteral("PRAGMA query_only=ON"),
                                                         QStringLiteral("PRAGMA busy_timeout=250"),
                                                     }
                                                   : QStringList{
                                                         QStringLiteral("PRAGMA journal_mode=WAL"),
                                                         QStringLiteral("PRAGMA synchronous=NORMAL"),
                                                         QStringLiteral("PRAGMA busy_timeout=5000"),
                                                         QStringLiteral(
                                                             "CREATE TABLE IF NOT EXISTS "
                                                             "search_documents(rowid INTEGER "
                                                             "PRIMARY KEY,email_id TEXT NOT NULL "
                                                             "UNIQUE,source_hash TEXT NOT NULL,"
                                                             "index_version INTEGER NOT NULL DEFAULT "
                                                             "1) STRICT"),
                                                         QStringLiteral(
                                                             "CREATE VIRTUAL TABLE IF NOT EXISTS "
                                                             "email_search_fts USING fts5(subject,"
                                                             "body,content='',contentless_delete=1,"
                                                             "tokenize='unicode61')"),
                                                     };
                for (const auto& statement : statements)
                {
                    if (!query.exec(statement))
                    {
                        m_error = error(QStringLiteral("Initialize mail search index"),
                                        query.lastError().text());
                        return;
                    }
                }
            }

            ~IndexConnection()
            {
                const QString name = m_name;
                m_database.close();
                m_database = {};
                QSqlDatabase::removeDatabase(name);
            }

            [[nodiscard]] QSqlDatabase& database()
            {
                return m_database;
            }
            [[nodiscard]] const std::optional<DatabaseError>& failure() const
            {
                return m_error;
            }

          private:
            QString m_name;
            QSqlDatabase m_database;
            std::optional<DatabaseError> m_error;
        };

        [[nodiscard]] QString indexPath(const DatabaseReadView& connection,
                                        const std::string_view accountId)
        {
            const QFileInfo databaseInfo{connection.database().databaseName()};
            return MailVault{
                QDir(databaseInfo.absolutePath()).filePath(QStringLiteral("mail-vault/v1"))}
                .searchIndexPath(accountId);
        }

        [[nodiscard]] bool isPhraseEscape(const QChar character)
        {
            return character == QLatin1Char('\'') || character == QLatin1Char('"') ||
                   character == QLatin1Char('\\');
        }

        [[nodiscard]] std::optional<QString> searchMatchExpression(const std::string_view text)
        {
            const QString input = QString::fromStdString(std::string{text});
            QStringList terms;
            qsizetype position = 0;
            while (position < input.size())
            {
                if (input.at(position).isSpace())
                {
                    ++position;
                    continue;
                }

                QString term;
                std::optional<qsizetype> phraseEnd;
                const QChar delimiter = input.at(position);
                if (delimiter == QLatin1Char('\'') || delimiter == QLatin1Char('"'))
                {
                    for (qsizetype end = position + 1; end < input.size(); ++end)
                    {
                        const QChar character = input.at(end);
                        if (character == QLatin1Char('\\') && end + 1 < input.size() &&
                            isPhraseEscape(input.at(end + 1)))
                        {
                            term += input.at(++end);
                        }
                        else if (character == delimiter)
                        {
                            phraseEnd = end + 1;
                            break;
                        }
                        else
                        {
                            term += character;
                        }
                    }
                }
                if (phraseEnd)
                {
                    position = *phraseEnd;
                }
                else
                {
                    // Unmatched quotes remain literal text rather than FTS syntax.
                    const qsizetype start = position;
                    while (position < input.size() && !input.at(position).isSpace())
                        ++position;
                    term = input.mid(start, position - start);
                }
                if (!term.trimmed().isEmpty())
                    terms.push_back(QStringLiteral("\"") +
                                    term.replace(QLatin1String("\""), QStringLiteral("\"\"")) +
                                    QLatin1Char('"'));
            }
            if (terms.isEmpty())
                return std::nullopt;
            // RFC 8621 4.4.1: separate unquoted words must all match the same Email. Implicit
            // FTS5 AND drops phrases that tokenize to nothing (such as "&"), whereas an explicit
            // AND with an empty phrase matches no rows at all.
            return terms.join(QLatin1Char(' '));
        }
    } // namespace

    struct MailSearchIndexWriter::State
    {
        explicit State(QString path) : writeScope(path), connection(path, false)
        {
        }

        ~State()
        {
            if (transactionActive)
                connection.database().rollback();
        }

        DatabaseWriteScope writeScope;
        IndexConnection connection;
        bool transactionActive = false;
    };

    MailSearchIndexWriter::MailSearchIndexWriter(std::unique_ptr<State> state)
        : m_state(std::move(state))
    {
    }

    MailSearchIndexWriter::MailSearchIndexWriter(MailSearchIndexWriter&&) noexcept = default;
    MailSearchIndexWriter&
    MailSearchIndexWriter::operator=(MailSearchIndexWriter&&) noexcept = default;
    MailSearchIndexWriter::~MailSearchIndexWriter() = default;

    std::variant<MailSearchIndexWriter, DatabaseError>
    MailSearchIndexWriter::open(const DatabaseConnection& cacheConnection,
                                const std::string_view accountId)
    {
        const DatabaseReadView readView{cacheConnection};
        auto state = std::make_unique<State>(indexPath(readView, accountId));
        if (state->connection.failure())
            return *state->connection.failure();
        if (!state->connection.database().transaction())
            return error(QStringLiteral("Begin mail search update"),
                         state->connection.database().lastError().text());
        state->transactionActive = true;
        return MailSearchIndexWriter{std::move(state)};
    }

    std::optional<DatabaseError> MailSearchIndexWriter::upsert(const SearchIndexDocument& document)
    {
        auto& database = m_state->connection.database();
        if (!m_state->transactionActive)
            return error(QStringLiteral("Update mail search index"),
                         QStringLiteral("writer transaction is not active"));

        QSqlQuery documentQuery{database};
        documentQuery.prepare(QStringLiteral(
            "INSERT INTO search_documents(email_id,source_hash,index_version) VALUES(:email,"
            ":hash,1) ON CONFLICT(email_id) DO UPDATE SET source_hash=excluded.source_hash,"
            "index_version=excluded.index_version RETURNING rowid"));
        documentQuery.bindValue(QStringLiteral(":email"), QString::fromStdString(document.emailId));
        documentQuery.bindValue(QStringLiteral(":hash"),
                                QString::fromStdString(document.sourceHash));
        if (!documentQuery.exec() || !documentQuery.next())
        {
            database.rollback();
            m_state->transactionActive = false;
            return error(QStringLiteral("Record indexed mail document"),
                         documentQuery.lastError().text());
        }
        const qlonglong rowId = documentQuery.value(0).toLongLong();
        documentQuery.finish();

        QSqlQuery deleteIndexQuery{database};
        deleteIndexQuery.prepare(QStringLiteral("DELETE FROM email_search_fts WHERE rowid=:rowid"));
        deleteIndexQuery.bindValue(QStringLiteral(":rowid"), rowId);
        if (!deleteIndexQuery.exec())
        {
            database.rollback();
            m_state->transactionActive = false;
            return error(QStringLiteral("Replace indexed mail document"),
                         deleteIndexQuery.lastError().text());
        }

        QSqlQuery indexQuery{database};
        indexQuery.prepare(QStringLiteral(
            "INSERT INTO email_search_fts(rowid,subject,body) VALUES(:rowid,:subject,:body)"));
        indexQuery.bindValue(QStringLiteral(":rowid"), rowId);
        indexQuery.bindValue(QStringLiteral(":subject"), document.subject);
        indexQuery.bindValue(QStringLiteral(":body"), document.body);
        if (!indexQuery.exec())
        {
            database.rollback();
            m_state->transactionActive = false;
            return error(QStringLiteral("Index mail document"), indexQuery.lastError().text());
        }
        return std::nullopt;
    }

    std::optional<DatabaseError> MailSearchIndexWriter::commit()
    {
        if (!m_state->transactionActive)
            return error(QStringLiteral("Commit mail search update"),
                         QStringLiteral("writer transaction is not active"));
        auto& database = m_state->connection.database();
        if (!database.commit())
            return error(QStringLiteral("Commit mail search update"), database.lastError().text());
        m_state->transactionActive = false;
        return std::nullopt;
    }

    MailSearchIndex::MailSearchIndex(const DatabaseConnection& cacheConnection)
        : m_cacheConnection(cacheConnection),
          m_writerConnection(const_cast<DatabaseConnection*>(&cacheConnection))
    {
    }

    MailSearchIndex::MailSearchIndex(const ReadOnlyDatabaseConnection& cacheConnection)
        : m_cacheConnection(cacheConnection)
    {
    }

    MailSearchIndex::MailSearchIndex(const DatabaseReadView& cacheConnection)
        : m_cacheConnection(cacheConnection)
    {
    }

    std::optional<DatabaseError> MailSearchIndex::upsert(const std::string_view accountId,
                                                         const SearchIndexDocument& document) const
    {
        if (m_writerConnection == nullptr)
            return error(QStringLiteral("Update mail search index"),
                         QStringLiteral("read-only cache access"));
        auto opened = MailSearchIndexWriter::open(*m_writerConnection, accountId);
        if (const auto* failure = std::get_if<DatabaseError>(&opened))
            return *failure;
        auto writer = std::get<MailSearchIndexWriter>(std::move(opened));
        if (const auto failure = writer.upsert(document))
            return failure;
        return writer.commit();
    }

    std::optional<DatabaseError> MailSearchIndex::remove(const std::string_view accountId,
                                                         const std::string_view emailId) const
    {
        if (m_writerConnection == nullptr)
            return error(QStringLiteral("Update mail search index"),
                         QStringLiteral("read-only cache access"));
        const QString path = indexPath(m_cacheConnection, accountId);
        const DatabaseWriteScope writeScope{path};
        IndexConnection connection{path, false};
        if (connection.failure())
            return connection.failure();
        QSqlQuery rowQuery{connection.database()};
        rowQuery.prepare(
            QStringLiteral("SELECT rowid FROM search_documents WHERE email_id=:email"));
        rowQuery.bindValue(QStringLiteral(":email"), QString::fromStdString(std::string{emailId}));
        if (!rowQuery.exec())
            return error(QStringLiteral("Find mail search document"), rowQuery.lastError().text());
        if (!rowQuery.next())
            return std::nullopt;
        const qlonglong rowId = rowQuery.value(0).toLongLong();
        rowQuery.finish();
        QSqlQuery indexQuery{connection.database()};
        indexQuery.prepare(QStringLiteral("DELETE FROM email_search_fts WHERE rowid=:rowid"));
        indexQuery.bindValue(QStringLiteral(":rowid"), rowId);
        if (!indexQuery.exec())
            return error(QStringLiteral("Remove indexed mail text"), indexQuery.lastError().text());
        QSqlQuery documentQuery{connection.database()};
        documentQuery.prepare(QStringLiteral("DELETE FROM search_documents WHERE email_id=:email"));
        documentQuery.bindValue(QStringLiteral(":email"),
                                QString::fromStdString(std::string{emailId}));
        if (!documentQuery.exec())
            return error(QStringLiteral("Remove mail search document"),
                         documentQuery.lastError().text());
        return std::nullopt;
    }

    std::variant<std::vector<std::string>, DatabaseError>
    MailSearchIndex::search(const std::string_view accountId, const std::string_view text,
                            const std::size_t limit) const
    {
        const auto match = searchMatchExpression(text);
        if (!match || limit == 0)
            return std::vector<std::string>{};
        IndexConnection connection{indexPath(m_cacheConnection, accountId), true};
        if (connection.failure())
            return *connection.failure();
        QSqlQuery query{connection.database()};
        query.prepare(QStringLiteral(
            "SELECT d.email_id FROM email_search_fts f JOIN search_documents d ON d.rowid=f.rowid "
            "WHERE email_search_fts MATCH :match ORDER BY bm25(email_search_fts) LIMIT :limit"));
        query.bindValue(QStringLiteral(":match"), *match);
        query.bindValue(QStringLiteral(":limit"), static_cast<qulonglong>(limit));
        if (!query.exec())
            return error(QStringLiteral("Search local mail index"), query.lastError().text());
        std::vector<std::string> ids;
        while (query.next())
            ids.push_back(query.value(0).toString().toStdString());
        return ids;
    }

    std::variant<std::vector<std::string>, DatabaseError>
    MailSearchIndex::searchAll(const std::string_view accountId, const std::string_view text) const
    {
        const auto match = searchMatchExpression(text);
        if (!match)
            return std::vector<std::string>{};
        IndexConnection connection{indexPath(m_cacheConnection, accountId), true};
        if (connection.failure())
            return *connection.failure();
        QSqlQuery query{connection.database()};
        query.prepare(QStringLiteral(
            "SELECT d.email_id FROM email_search_fts f JOIN search_documents d ON d.rowid=f.rowid "
            "WHERE email_search_fts MATCH :match ORDER BY bm25(email_search_fts)"));
        query.bindValue(QStringLiteral(":match"), *match);
        if (!query.exec())
            return error(QStringLiteral("Search complete local mail index"),
                         query.lastError().text());
        std::vector<std::string> ids;
        while (query.next())
            ids.push_back(query.value(0).toString().toStdString());
        return ids;
    }

    std::variant<std::vector<std::string>, DatabaseError>
    MailSearchIndex::searchAllBody(const std::string_view accountId,
                                   const std::string_view text) const
    {
        const auto match = searchMatchExpression(text);
        if (!match)
            return std::vector<std::string>{};
        IndexConnection connection{indexPath(m_cacheConnection, accountId), true};
        if (connection.failure())
            return *connection.failure();
        QSqlQuery query{connection.database()};
        query.prepare(QStringLiteral(
            "SELECT d.email_id FROM email_search_fts f JOIN search_documents d ON d.rowid=f.rowid "
            "WHERE email_search_fts MATCH :match ORDER BY bm25(email_search_fts)"));
        const QString bodyMatch = QStringLiteral("body : (") + *match + QLatin1Char(')');
        query.bindValue(QStringLiteral(":match"), bodyMatch);
        if (!query.exec())
            return error(QStringLiteral("Search complete local mail body index"),
                         query.lastError().text());
        std::vector<std::string> ids;
        while (query.next())
            ids.push_back(query.value(0).toString().toStdString());
        return ids;
    }

    std::optional<DatabaseError> MailSearchIndex::rebuild(const std::string_view accountId) const
    {
        if (m_writerConnection == nullptr)
            return error(QStringLiteral("Rebuild mail search index"),
                         QStringLiteral("read-only cache access"));
        const QString path = indexPath(m_cacheConnection, accountId);
        if (QFileInfo::exists(path) && !QFile::remove(path))
            return error(QStringLiteral("Remove old mail search index"), path);
        return std::nullopt;
    }
} // namespace javelin::jmap::cache
