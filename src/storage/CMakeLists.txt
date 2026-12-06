# Read-only cache/storage surface shared by the daemon and GUI process. Public compatibility
# headers remain at their established include paths, while implementations live under storage.
add_library(javelin_cache_read STATIC)
javelin_target_sources(javelin_cache_read FILES
    src/app/runtime/CacheAccessBarrier.cpp
    src/app/CacheAccessBarrier.h
    src/app/runtime/CacheLocationProvider.cpp
    src/app/CacheLocationProvider.h
    src/storage/DatabaseError.h
    src/storage/migrations/DefaultMigrationSteps.h
    src/storage/migrations/DefaultMigrations.cpp
    src/storage/migrations/BaselineSchema.cpp
    src/storage/migrations/MigrationRunner.cpp
    src/storage/migrations/MigrationRunner.h
    src/storage/sqlite/DatabaseConnection.h
    src/storage/sqlite/DatabaseInfrastructure.cpp
    src/storage/messages/EmailReadRepository.cpp
    src/jmap/cache/AccountIdentity.h
    src/jmap/cache/EmailReadRepository.h
    src/jmap/cache/MessageContentTypes.h
    src/storage/messages/MessageAuthActionDetector.cpp
    src/jmap/cache/MessageAuthActionDetector.h
    src/storage/messages/MessageViewService.cpp
    src/jmap/cache/MessageViewService.h
    src/jmap/cache/MessageViewReader.h
    src/storage/messages/MimeMessageParser.cpp
    src/jmap/cache/MimeMessageParser.h
    src/storage/messages/MailVault.cpp
    src/jmap/cache/MailVault.h
    src/storage/messages/RawMessageSourceReadRepository.cpp
    src/jmap/cache/RawMessageSourceReadRepository.h
    src/storage/messages/ScheduledSendReadRepository.cpp
    src/jmap/cache/ScheduledSendReadRepository.h
    src/jmap/render/HtmlMessageDocumentBuilder.cpp
    src/jmap/render/HtmlMessageDocumentBuilder.h
    src/jmap/render/HtmlTextExtractor.cpp
    src/jmap/render/HtmlTextExtractor.h
    src/jmap/render/InlineMessageUrl.cpp
    src/jmap/render/InlineMessageUrl.h
)
target_include_directories(javelin_cache_read PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
)
target_link_libraries(javelin_cache_read
    PUBLIC
        KF6::Mime
        Qt::Concurrent
        Qt::Core
        Qt::Sql
    PRIVATE
        KF6::Codecs
        glaze::glaze
)
javelin_set_project_warnings(javelin_cache_read)
javelin_enable_static_analysis(javelin_cache_read)
javelin_enable_sanitizers(javelin_cache_read)
