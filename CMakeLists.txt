cmake_minimum_required(VERSION 3.25)
project(Javelin-Mail VERSION 0.1.0 LANGUAGES CXX)

set(JAVELIN_MIN_QT_VERSION "6.10.0")
set(JAVELIN_MIN_KF_VERSION "6.27.0")
set(JAVELIN_MIN_PIM_VERSION "6.8.0")

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(JAVELIN_ENABLE_LOCAL_DATA_INSTALL "Copy app data into the active install prefix during builds" ON)
option(JAVELIN_ENABLE_FASTTEXT_LANGUAGE_DETECTION "Use fastText for local mail language detection" ON)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
    set(JAVELIN_BERGAMOT_DEFAULT ON)
else()
    set(JAVELIN_BERGAMOT_DEFAULT OFF)
endif()
option(JAVELIN_ENABLE_BERGAMOT_TRANSLATION
       "Build native local message translation"
       ${JAVELIN_BERGAMOT_DEFAULT})
if(JAVELIN_ENABLE_BERGAMOT_TRANSLATION AND
   NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
    message(FATAL_ERROR "Native Bergamot translation is currently supported only on x86-64")
endif()
option(JAVELIN_INSTALL_SYSTEMD_USER_SERVICE "Install the javelind systemd user unit" ON)

include(cmake/Warnings.cmake)
include(cmake/Dependencies.cmake)
include(cmake/StaticAnalysis.cmake)
include(cmake/Sanitizers.cmake)
include(cmake/SourceOwnership.cmake)
include(CTest)

# 1. Find Qt6 FIRST
find_package(Qt6 ${JAVELIN_MIN_QT_VERSION} REQUIRED COMPONENTS Core DBus Network Sql Widgets PrintSupport Concurrent WebEngineCore WebEngineWidgets Svg WebSockets)

# 2. Fetch Dependencies BEFORE KDE is allowed to load
javelin_configure_dependencies()
qcoro_enable_coroutines()

# 3. NOW it is safe to load ECM and KDE Frameworks
find_package(ECM ${JAVELIN_MIN_KF_VERSION} REQUIRED NO_MODULE)
list(APPEND CMAKE_MODULE_PATH ${ECM_MODULE_PATH})
include(KDEInstallDirs)
include(KDECMakeSettings)
include(KDECompilerSettings NO_POLICY_SCOPE)
include(FeatureSummary)

get_filename_component(JAVELIN_INSTALL_BINDIR_ABSOLUTE
                       "${KDE_INSTALL_BINDIR}" ABSOLUTE
                       BASE_DIR "${CMAKE_INSTALL_PREFIX}")
set(JAVELIN_DAEMON_EXECUTABLE "${JAVELIN_INSTALL_BINDIR_ABSOLUTE}/javelind")
configure_file(
    "${PROJECT_SOURCE_DIR}/res/javelind.service.in"
    "${CMAKE_CURRENT_BINARY_DIR}/javelind.service"
    @ONLY
)

find_package(KF6 ${JAVELIN_MIN_KF_VERSION} REQUIRED COMPONENTS Codecs Config ConfigWidgets XmlGui CoreAddons I18n JobWidgets KIO Sonnet TextEditor Wallet WidgetsAddons)
find_package(KF6Mime ${JAVELIN_MIN_KF_VERSION} REQUIRED)
find_package(KPim6MessageComposer ${JAVELIN_MIN_PIM_VERSION} REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(CANBERRA REQUIRED IMPORTED_TARGET libcanberra)

qt_standard_project_setup()

set(JAVELIN_FASTTEXT_SOURCE_MODEL_PATH
    "${PROJECT_SOURCE_DIR}/res/models/fasttext/lid.176.ftz")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             "${JAVELIN_FASTTEXT_SOURCE_MODEL_PATH}")
if(JAVELIN_ENABLE_FASTTEXT_LANGUAGE_DETECTION AND
   NOT EXISTS "${JAVELIN_FASTTEXT_SOURCE_MODEL_PATH}")
    message(FATAL_ERROR
            "JAVELIN_ENABLE_FASTTEXT_LANGUAGE_DETECTION is enabled, but the fastText model is missing: "
            "${JAVELIN_FASTTEXT_SOURCE_MODEL_PATH}")
endif()

set(JAVELIN_FASTTEXT_LANGUAGE_MODEL_PATH
    "${CMAKE_INSTALL_PREFIX}/${KDE_INSTALL_DATADIR}/javelinmail/models/fasttext/lid.176.ftz")

add_subdirectory(src/protocol)
add_subdirectory(src/storage)

add_library(javelin_observability STATIC)
javelin_target_sources(javelin_observability FILES
    src/observability/LogStore.cpp
    src/app/LogStore.h
    src/observability/PerformanceMetrics.cpp
    src/app/PerformanceMetrics.h
)
target_include_directories(javelin_observability PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
)
target_link_libraries(javelin_observability PUBLIC Qt::Core)
javelin_set_project_warnings(javelin_observability)
javelin_enable_static_analysis(javelin_observability)
javelin_enable_sanitizers(javelin_observability)

# QObject application contracts are shared by the daemon and GUI process. Keeping their
# metaobjects in one target avoids each executable/test graph regenerating the same contract code.
add_library(javelin_app_contracts STATIC)
javelin_target_sources(javelin_app_contracts FILES
    src/app/CalendarApplicationPorts.h
    src/app/MailApplicationEventsPorts.h
    src/app/MessageListSession.h
    src/app/MessageNavigationPort.h
    src/app/UndoApplicationPorts.h
)
target_include_directories(javelin_app_contracts PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
)
target_link_libraries(javelin_app_contracts
    PUBLIC
        QCoro6::Core
        Qt::Core
        Qt::Sql
)
javelin_set_project_warnings(javelin_app_contracts)
javelin_enable_static_analysis(javelin_app_contracts)
javelin_enable_sanitizers(javelin_app_contracts)

# Server-independent mail/cache model shared by the protocol stack and the GUI process. It may
# touch SQLite, but it has no transport or Widgets/WebEngine dependency.
add_library(javelin_mail_model STATIC)
javelin_target_sources(javelin_mail_model FILES
    src/jmap/api/PatchObject.cpp
    src/jmap/api/PatchObject.h
    src/jmap/api/AccountCapabilityDetails.cpp
    src/storage/account/AccountReadRepository.cpp
    src/jmap/cache/AccountReadRepository.h
    src/storage/contacts/ContactRepository.cpp
    src/jmap/cache/ContactRepository.h
    src/storage/identity/IdentityRepository.cpp
    src/jmap/cache/IdentityRepository.h
    src/jmap/cache/EmailListSortSql.h
    src/storage/messages/MailSearchIndex.cpp
    src/jmap/cache/MailSearchIndex.h
    src/storage/messages/MailSearchReadRepository.cpp
    src/jmap/cache/MailSearchReadRepository.h
    src/jmap/cache/MailSearchReader.h
    src/storage/messages/MailTagReadRepository.cpp
    src/jmap/cache/MailTagReadRepository.h
    src/jmap/cache/MailTagReader.h
    src/storage/messages/MailboxStatisticsReadRepository.cpp
    src/jmap/cache/MailboxStatisticsReadRepository.h
    src/jmap/cache/MailboxStatisticsReader.h
    src/storage/messages/MailboxMessageReadRepository.cpp
    src/jmap/cache/MailboxMessageReadRepository.h
    src/jmap/cache/MailboxMessageReader.h
    src/storage/messages/MailboxFilterReadRepository.cpp
    src/jmap/cache/MailboxFilterReadRepository.h
    src/jmap/cache/MailboxFilterReader.h
    src/storage/messages/MailboxReadRepository.cpp
    src/jmap/cache/MailboxReadRepository.h
    src/storage/messages/MailboxRepository.cpp
    src/jmap/cache/MailboxRepository.h
    src/storage/messages/MailboxWindowRepository.cpp
    src/jmap/cache/MailboxWindowRepository.h
    src/storage/messages/MessageListReadSupport.cpp
    src/jmap/cache/MessageListReadSupport.h
    src/jmap/cache/MessageListReadTypes.h
    src/storage/messages/MessageSummaryReadRepository.cpp
    src/jmap/cache/MessageSummaryReadRepository.h
    src/jmap/cache/MessageSummaryReader.h
    src/storage/messages/SearchWindowReadRepository.cpp
    src/jmap/cache/SearchWindowReadRepository.h
    src/storage/messages/MailboxWindowReadRepository.cpp
    src/jmap/cache/MailboxWindowReadRepository.h
    src/storage/messages/QueryWindowReadRepository.cpp
    src/jmap/cache/QueryWindowReadRepository.h
    src/jmap/cache/QueryWindowReader.h
    src/storage/messages/ThreadReadRepository.cpp
    src/jmap/cache/ThreadReadRepository.h
    src/jmap/cache/ThreadReader.h
    src/storage/messages/SearchWindowRepository.cpp
    src/jmap/cache/SearchWindowRepository.h
    src/storage/sync/SyncStateRepository.cpp
    src/jmap/cache/SyncStateRepository.h
    src/jmap/calendar/CalendarEventEditing.cpp
    src/jmap/calendar/CalendarEventEditing.h
    src/jmap/contacts/ContactIdentityLookup.cpp
    src/jmap/contacts/ContactIdentityLookup.h
    src/jmap/contacts/ContactInterchange.cpp
    src/jmap/contacts/ContactInterchange.h
    src/jmap/contacts/ContactTypes.cpp
    src/jmap/contacts/ContactTypes.h
    src/jmap/domain/MailEntityParsers.cpp
    src/jmap/domain/MailEntityParsers.h
    src/jmap/domain/MailEntities.h
    src/jmap/search/EmailSearch.cpp
    src/jmap/search/EmailSearch.h
    src/jmap/sync/MailboxQueryDescriptor.cpp
    src/jmap/sync/MailboxQueryDescriptor.h
)
target_include_directories(javelin_mail_model PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
)
target_link_libraries(javelin_mail_model
    PUBLIC
        javelin_cache_read
        Qt::Core
    PRIVATE
        glaze::glaze
        Qt::Concurrent
        Qt::Sql
)
target_compile_options(javelin_mail_model PRIVATE -fexceptions)
javelin_set_project_warnings(javelin_mail_model)
javelin_enable_static_analysis(javelin_mail_model)
javelin_enable_sanitizers(javelin_mail_model)

# Application-side list/navigation services are used by both process compositions. They depend on
# the local mail model and typed application contracts, but not on daemon transports or GUI widgets.
add_library(javelin_app_shared STATIC)
javelin_target_sources(javelin_app_shared FILES
    src/app/messages/MailboxSession.cpp
    src/app/MailboxSession.h
    src/app/messages/OutboxSession.cpp
    src/app/OutboxSession.h
    src/app/messages/MessageListSessionFactoryService.cpp
    src/app/MessageListSessionFactoryService.h
    src/app/messages/MessageNavigationCoordinator.cpp
    src/app/MessageNavigationCoordinator.h
    src/app/runtime/ProcessInstanceLock.cpp
    src/app/ProcessInstanceLock.h
    src/app/messages/SearchSession.cpp
    src/app/SearchSession.h
)
target_include_directories(javelin_app_shared PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
)
target_link_libraries(javelin_app_shared
    PUBLIC
        javelin_app_contracts
        javelin_cache_read
        javelin_mail_model
        Qt::Core
    PRIVATE
        KF6::I18n
        QCoro6::Core
        Qt::Concurrent
)
target_compile_options(javelin_app_shared PRIVATE -fexceptions)
javelin_set_project_warnings(javelin_app_shared)
javelin_enable_static_analysis(javelin_app_shared)
javelin_enable_sanitizers(javelin_app_shared)

add_library(javelin_jmap STATIC)
javelin_target_sources(javelin_jmap DIRECTORIES src/jmap src/storage)
target_include_directories(javelin_jmap PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
)
target_link_libraries(javelin_jmap
    PUBLIC
        javelin_cache_read
        javelin_mail_model
        QCoro6::Coro
        Qt::Core
        Qt::Network
        Qt::Sql
        Qt::WebSockets
        KF6::Mime
    PRIVATE
        KF6::Codecs
        QCoro6::Network
        Qt::Concurrent
        glaze::glaze
)
javelin_set_project_warnings(javelin_jmap)
javelin_enable_static_analysis(javelin_jmap)
javelin_enable_sanitizers(javelin_jmap)

set(javelin_bergamot_sources
    src/gui/translation/TranslationModelManifest.h
    src/gui/translation/TranslationModelManifest.cpp
    src/gui/translation/TranslationModelStore.h
    src/gui/translation/TranslationModelStore.cpp
    src/gui/translation/BergamotTranslationBackend.h
    src/gui/translation/BergamotTranslationBackend.cpp
)
add_library(javelin_translation STATIC)
if(JAVELIN_ENABLE_BERGAMOT_TRANSLATION)
    javelin_target_sources(javelin_translation DIRECTORIES src/gui/translation)
else()
    javelin_target_sources(javelin_translation DIRECTORIES src/gui/translation
        EXCLUDE ${javelin_bergamot_sources})
endif()
target_include_directories(javelin_translation PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
)
target_link_libraries(javelin_translation
    PUBLIC
        QCoro6::Core
        Qt::Core
    PRIVATE
        QCoro6::Network
        Qt::Concurrent
        Qt::Network
        Qt::Sql
        KF6::I18n
)
if(JAVELIN_ENABLE_FASTTEXT_LANGUAGE_DETECTION)
    target_link_libraries(javelin_translation PRIVATE fasttext_javelin)
    target_compile_definitions(javelin_translation
        PUBLIC
            JAVELIN_ENABLE_FASTTEXT_LANGUAGE_DETECTION=1
            JAVELIN_FASTTEXT_LANGUAGE_MODEL_PATH=\"${JAVELIN_FASTTEXT_LANGUAGE_MODEL_PATH}\"
    )
else()
    target_compile_definitions(javelin_translation
        PUBLIC JAVELIN_ENABLE_FASTTEXT_LANGUAGE_DETECTION=0)
endif()
if(JAVELIN_ENABLE_BERGAMOT_TRANSLATION)
    target_link_libraries(javelin_translation PRIVATE
        bergamot-translator-source
        PkgConfig::ZSTD
    )
    target_compile_definitions(javelin_translation PUBLIC
        JAVELIN_ENABLE_BERGAMOT_TRANSLATION=1
        JAVELIN_SSPLIT_PREFIX_DIR=\"${CMAKE_INSTALL_PREFIX}/${KDE_INSTALL_DATADIR}/javelinmail/models/ssplit\"
    )
    target_include_directories(javelin_translation SYSTEM PRIVATE
        "${JAVELIN_BERGAMOT_SOURCE_DIR}/inference"
        "${JAVELIN_BERGAMOT_SOURCE_DIR}/inference/src"
    )
else()
    target_compile_definitions(javelin_translation PUBLIC
        JAVELIN_ENABLE_BERGAMOT_TRANSLATION=0)
endif()
target_compile_options(javelin_translation PRIVATE -fexceptions)
javelin_set_project_warnings(javelin_translation)
javelin_enable_static_analysis(javelin_translation)
javelin_enable_sanitizers(javelin_translation)

add_library(javelin_gui STATIC)
javelin_target_sources(javelin_gui DIRECTORIES src/gui)
qt_add_resources(javelin_gui "javelin_darkreader"
    PREFIX "/vendor/darkreader"
    BASE "res/vendor/darkreader"
    FILES
        "res/vendor/darkreader/darkreader.js"
)

javelin_forbid_source_patterns(javelin_gui
    MESSAGE "The GUI renders cache state and talks to the daemon through application ports"
    PATTERNS
        "#include \"(daemon|desktop)/"
        "#include \"jmap/api/(Transport|MethodEnvelope)\\.h\""
        "#include \"jmap/cache/(AccountRepository|ContactRepository|IdentityRepository|MessageViewService)\\.h\""
        "#include \"jmap/calendar/Calendar(CacheReader|ProtocolClient|SyncEngine|MutationEngine)\\.h\""
        "#include \"jmap/contacts/Contact(ProtocolClient|SyncEngine|MutationEngine|MediaService)\\.h\""
        "#include \"jmap/sieve/Sieve(ProtocolClient|MutationEngine)\\.h\""
        "#include \"jmap/sync/Mailbox(State)?RefreshExecutor\\.h\""
        "javelin::jmap::cache::Database(Connection|Transaction|WriteScope)"
        "app/(AccountRuntimeManager|Mail(Query|Mutation)?ApplicationService|MessageContentApplicationService|MailNotificationService|(Contact|Calendar|Sieve)ApplicationService|ComposeService|WorkScheduler|MessageNavigationCoordinator)\\.h"
        "javelin::app::(AccountRuntimeManager|Mail(Query|Mutation)?ApplicationService|MessageContentApplicationService|MailNotificationService|(Contact|Calendar|Sieve)ApplicationService|ContactCommandService|ComposeService|AccountSyncCoordinator|DaemonServices|WorkScheduler|MessageNavigationCoordinator|UndoManager)"
        "AccountSyncConfiguration"
        "javelin::jmap::(MailboxPage|MessageSearch)(Result|Summary)"
        "javelin::jmap::LiveConnectionSettings"
        "javelin::jmap::api::((AddressBook|ContactCard)(Set|Copy)Request|ContactDocument)"
        "javelin::jmap::submission::ComposeService"
)
target_include_directories(javelin_gui PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
)
target_link_libraries(javelin_gui
    PUBLIC
        Qt::Core
        Qt::Network
        Qt::Sql
        Qt::Svg
        Qt::Widgets
        Qt::PrintSupport
        Qt::WebEngineWidgets
        KF6::ConfigWidgets
        KF6::I18n
        KF6::JobWidgets
        KF6::KIOGui
        KF6::KIOWidgets
        KF6::SonnetUi
        KF6::WidgetsAddons
        KF6::XmlGui
        KF6::TextEditor
        KPim6::MessageComposer
        QCoro6::Coro
        javelin_translation
    PRIVATE
        Qt::Concurrent
        javelin_cache_read
        javelin_app_shared
        javelin_observability
)
javelin_set_project_warnings(javelin_gui)
javelin_enable_static_analysis(javelin_gui)
javelin_enable_sanitizers(javelin_gui)
# QCoro uses exceptions internally
target_compile_options(javelin_gui PRIVATE -fexceptions)

# The exact build identity: the GUI and daemon refuse to talk across builds, so every commit and
# every dirty tree gets its own revision.
set(JAVELIN_BUILD_REVISION_HEADER "${CMAKE_CURRENT_BINARY_DIR}/generated/BuildRevision.h")
add_custom_target(javelin_build_revision
    COMMAND ${CMAKE_COMMAND}
        -DSOURCE_DIR=${PROJECT_SOURCE_DIR}
        -DVERSION=${PROJECT_VERSION}
        -DOUTPUT=${JAVELIN_BUILD_REVISION_HEADER}
        -P ${PROJECT_SOURCE_DIR}/cmake/BuildRevision.cmake
    BYPRODUCTS ${JAVELIN_BUILD_REVISION_HEADER}
    COMMENT "Recording the build revision"
    VERBATIM
)

qt_add_executable(javelind)
javelin_target_sources(javelind FILES src/daemon/main.cpp)
target_link_libraries(javelind
    PRIVATE
        javelin_daemon_core
        Qt::Core
        KF6::I18n
)
target_compile_definitions(javelind PRIVATE JAVELIN_APP_VERSION="${PROJECT_VERSION}")
target_include_directories(javelind PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
add_dependencies(javelind javelin_build_revision)
target_compile_options(javelind PRIVATE -fexceptions)
javelin_set_project_warnings(javelind)
javelin_enable_static_analysis(javelind)
javelin_enable_sanitizers(javelind)

add_library(javelin_daemon_core STATIC)
javelin_target_sources(javelin_daemon_core DIRECTORIES src/app src/daemon src/desktop)
target_include_directories(javelin_daemon_core PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
)
target_link_libraries(javelin_daemon_core
    PUBLIC
        Qt::Core
        javelin_app_contracts
        javelin_app_shared
        javelin_protocol
        javelin_jmap
    PRIVATE
        QCoro6::Network
        Qt::Concurrent
        Qt::DBus
        Qt::Network
        KF6::ConfigCore
        KF6::I18n
        KF6::Wallet
        PkgConfig::CANBERRA
        glaze::glaze
        javelin_observability
)
javelin_set_project_warnings(javelin_daemon_core)
javelin_enable_static_analysis(javelin_daemon_core)
javelin_enable_sanitizers(javelin_daemon_core)
# QCoro and daemon composition use exceptions internally
target_compile_options(javelin_daemon_core PRIVATE -fexceptions)

# GCC 16 can produce false -Wmaybe-uninitialized diagnostics from coroutine-frame
# destruction during LTO. Keep LTO enabled for the package as a whole, but compile
# the two affected translation units without LTO so link-time analysis cannot
# manufacture warnings for std::string/std::optional frame slots.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU"
   AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 16
   AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 17)
    set_property(SOURCE
        src/app/calendar/CalendarInvitationService.cpp
        src/app/undo/MailTransferHistoryService.cpp
        APPEND PROPERTY COMPILE_OPTIONS -fno-lto)
endif()

# Phase 11 composition checks.  The daemon target is the socket-safe half of
# the application graph.  The GUI bootstrap consumes only the typed protocol,
# read-only cache, and presentation targets.
get_target_property(javelin_cache_read_links javelin_cache_read LINK_LIBRARIES)
if(javelin_cache_read_links MATCHES "Qt::(Widgets|Gui)|Qt::WebEngine")
    message(FATAL_ERROR "javelin_cache_read must remain usable from QCoreApplication processes")
endif()
get_target_property(javelin_jmap_links javelin_jmap LINK_LIBRARIES)
if(javelin_jmap_links MATCHES "Qt::(Widgets|Gui)|Qt::WebEngine")
    message(FATAL_ERROR "javelin_jmap must remain usable from QCoreApplication processes")
endif()
get_target_property(javelin_daemon_core_links javelin_daemon_core LINK_LIBRARIES)
if(javelin_daemon_core_links MATCHES "Qt::(Widgets|Gui)|Qt::WebEngine")
    message(FATAL_ERROR "javelin_daemon_core must not link GUI or WebEngine targets")
endif()
get_target_property(javelin_gui_links javelin_gui LINK_LIBRARIES)
if(javelin_gui_links MATCHES "javelin_daemon_core|javelin_jmap")
    message(FATAL_ERROR "javelin_gui must not link daemon or JMAP transport targets")
endif()
javelin_forbid_source_patterns(javelin_daemon_core
    MESSAGE "The daemon has no widgets or web views"
    PATTERNS "QWebEngine|QWidget|QApplication|MainWindow" "#include \"(gui|client)/"
)

add_library(javelin_gui_session STATIC)
javelin_target_sources(javelin_gui_session FILES
    src/client/GuiDaemonSession.cpp
    src/client/GuiDaemonSession.h
    src/client/GuiMailApplicationEvents.cpp
    src/client/GuiMailApplicationEvents.h
    src/client/RemoteActionClient.cpp
    src/client/RemoteActionClient.h
)
target_include_directories(javelin_gui_session PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
)
target_link_libraries(javelin_gui_session
    PUBLIC
        javelin_app_contracts
        javelin_protocol
        Qt::Core
    PRIVATE
        javelin_cache_read
        javelin_observability
)
javelin_set_project_warnings(javelin_gui_session)
javelin_enable_static_analysis(javelin_gui_session)
javelin_enable_sanitizers(javelin_gui_session)
target_compile_options(javelin_gui_session PRIVATE -fexceptions)
# The session decides from its install location whether it may use the packaged user service and
# replace a daemon from another build.
target_compile_definitions(javelin_gui_session PRIVATE
    JAVELIN_INSTALL_BINDIR="${JAVELIN_INSTALL_BINDIR_ABSOLUTE}"
)

qt_add_executable(javelin)
javelin_target_sources(javelin DIRECTORIES src/client)
target_link_libraries(javelin
    PRIVATE
        javelin_protocol
        javelin_cache_read
        javelin_gui
        javelin_app_shared
        javelin_gui_session
        javelin_observability
        glaze::glaze
        QCoro6::Core
        Qt::Widgets
)
file(GLOB javelin_runtime_icon_resources CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/res/thunderbird-icons/*.svg"
)
qt_add_resources(javelin "javelin_runtime_icons"
    PREFIX "/icons"
    BASE "${CMAKE_CURRENT_SOURCE_DIR}/res"
    FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/res/icon.svg"
        ${javelin_runtime_icon_resources}
)
qt_add_resources(javelin "javelin_runtime_darkreader"
    PREFIX "/vendor/darkreader"
    BASE "${CMAKE_CURRENT_SOURCE_DIR}/res/vendor/darkreader"
    FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/res/vendor/darkreader/darkreader.js"
)
if(JAVELIN_ENABLE_BERGAMOT_TRANSLATION)
    set_source_files_properties(
        "${JAVELIN_BERGAMOT_SOURCE_DIR}/LICENSE"
        PROPERTIES QT_RESOURCE_ALIAS "MPL-2.0.txt")
    qt_add_resources(javelin "javelin_translation_models"
        PREFIX "/javelin/translation"
        BASE "${CMAKE_CURRENT_SOURCE_DIR}/res/models/translations"
        FILES
            "${CMAKE_CURRENT_SOURCE_DIR}/res/models/translations/manifest-v1.json"
    )
    qt_add_resources(javelin "javelin_translation_licenses"
        PREFIX "/javelin/translation/licenses"
        FILES
            "${JAVELIN_BERGAMOT_SOURCE_DIR}/LICENSE"
    )
endif()
target_compile_definitions(javelin PRIVATE
    JAVELIN_APP_VERSION="${PROJECT_VERSION}"
    JAVELIN_INSTALL_BINDIR="${JAVELIN_INSTALL_BINDIR_ABSOLUTE}"
)
target_include_directories(javelin PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
add_dependencies(javelin javelin_build_revision)
target_compile_options(javelin PRIVATE -fexceptions)
javelin_set_project_warnings(javelin)
javelin_enable_static_analysis(javelin)
javelin_enable_sanitizers(javelin)

add_custom_target(extract-translations
    COMMAND ${CMAKE_COMMAND}
        -DJAVELIN_SOURCE_DIR=${PROJECT_SOURCE_DIR}
        -DJAVELIN_TRANSLATION_DOMAIN=javelinmail
        -DJAVELIN_TRANSLATION_OUTPUT=${PROJECT_SOURCE_DIR}/po/javelinmail.pot
        -P ${PROJECT_SOURCE_DIR}/cmake/ExtractTranslations.cmake
    COMMENT "Extracting KI18n messages"
    VERBATIM
)

ki18n_install(po)

get_target_property(javelin_bootstrap_links javelin LINK_LIBRARIES)
if(javelin_bootstrap_links MATCHES "javelin_daemon_core|javelin_jmap")
    message(FATAL_ERROR "javelin GUI bootstrap must not link daemon or JMAP transport targets")
endif()
get_target_property(javelind_links javelind LINK_LIBRARIES)
if(javelind_links MATCHES "javelin_gui|Qt::(Widgets|WebEngine)")
    message(FATAL_ERROR "javelind must not link GUI or WebEngine targets")
endif()
get_target_property(javelin_mail_model_links javelin_mail_model LINK_LIBRARIES)
if(javelin_mail_model_links MATCHES "javelin_(jmap|daemon_core)|Qt::(Network|Widgets)|Qt::WebEngine")
    message(FATAL_ERROR "javelin_mail_model must remain transport- and GUI-independent")
endif()
get_target_property(javelin_app_shared_links javelin_app_shared LINK_LIBRARIES)
if(javelin_app_shared_links MATCHES "javelin_(jmap|daemon_core)|Qt::(Network|Widgets)|Qt::WebEngine")
    message(FATAL_ERROR "javelin_app_shared must remain usable by both process compositions")
endif()

# Phase 10 physical ownership guard. Application implementations live in focused feature/runtime
# directories, while cache persistence implementations live under storage rather than jmap/cache.
file(GLOB javelin_app_root_implementations CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/app/*.cpp")
if(javelin_app_root_implementations)
    message(FATAL_ERROR
        "Application implementations must not return to src/app: ${javelin_app_root_implementations}")
endif()
file(GLOB javelin_legacy_cache_implementations CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/jmap/cache/*.cpp")
if(javelin_legacy_cache_implementations)
    message(FATAL_ERROR
        "Cache persistence implementations belong under src/storage: ${javelin_legacy_cache_implementations}")
endif()

# Canonical settings belong to the daemon; only the translation cache keeps GUI-local settings.
foreach(target IN ITEMS javelin_translation javelin_gui javelin)
    javelin_forbid_source_patterns(${target}
        MESSAGE "Production GUI source accesses canonical QSettings"
        PATTERNS "QSettings"
        EXCEPT src/gui/translation/TranslationSettingsStore.cpp
    )
endforeach()

qt_add_executable(jmap-transport-benchmark
    src/tools/JmapTransportBenchmark.cpp
)
target_link_libraries(jmap-transport-benchmark PRIVATE javelin_jmap Qt::Core Qt::Network)
target_compile_options(jmap-transport-benchmark PRIVATE -fexceptions)
javelin_set_project_warnings(jmap-transport-benchmark)
javelin_enable_sanitizers(jmap-transport-benchmark)

qt_add_executable(jmap-query
    src/tools/JmapQuery.cpp
)
target_link_libraries(jmap-query PRIVATE javelin_daemon_core Qt::Core Qt::Network glaze::glaze)
target_compile_options(jmap-query PRIVATE -fexceptions)
javelin_set_project_warnings(jmap-query)
javelin_enable_sanitizers(jmap-query)

qt_add_executable(javelin-undo-live-check
    src/tools/UndoRedoAutonomousSuite.cpp
    src/tools/UndoRedoAutonomousSuite.h
    src/tools/UndoRedoLiveCheck.cpp
)
target_link_libraries(javelin-undo-live-check PRIVATE javelin_daemon_core Qt::Widgets)
target_compile_options(javelin-undo-live-check PRIVATE -fexceptions)
javelin_set_project_warnings(javelin-undo-live-check)
javelin_enable_sanitizers(javelin-undo-live-check)

# KDEInstallDirs can leave KDE_INSTALL_KXMLGUIDIR empty in some local/dev
# configurations; default to the documented DATAROOTDIR/kxmlgui5 location.
if(NOT KDE_INSTALL_KXMLGUIDIR)
    set(KDE_INSTALL_KXMLGUIDIR "${KDE_INSTALL_DATAROOTDIR}/kxmlgui5")
endif()
if(NOT KDE_INSTALL_ICONDIR)
    set(KDE_INSTALL_ICONDIR "${KDE_INSTALL_DATAROOTDIR}/icons")
endif()

# Install data files (KXMLGUI .rc, etc.) into the local install prefix so
# KXmlGuiWindow can find them at runtime.  We copy only our own files
# rather than running `cmake --install` (which would also try to install
# FetchContent dependencies).
set(_local_kxmlgui_dir "${CMAKE_INSTALL_PREFIX}/${KDE_INSTALL_KXMLGUIDIR}/javelinmail")
set(_local_kxmlgui_runtime_dir
    "${CMAKE_INSTALL_PREFIX}/${KDE_INSTALL_DATADIR}/kxmlgui/javelinmail")
set(_local_icon_theme_dir "${CMAKE_INSTALL_PREFIX}/${KDE_INSTALL_ICONDIR}")
set(_local_knotifyrc_dir "${CMAKE_INSTALL_PREFIX}/${KDE_INSTALL_KNOTIFYRCDIR}")
if(JAVELIN_ENABLE_BERGAMOT_TRANSLATION)
    set(_ssplit_prefix_source_dir
        "${JAVELIN_BERGAMOT_SOURCE_DIR}/inference/3rd_party/ssplit-cpp/nonbreaking_prefixes")
    set(_local_ssplit_prefix_dir
        "${CMAKE_INSTALL_PREFIX}/${KDE_INSTALL_DATADIR}/javelinmail/models/ssplit")
    set(_local_translation_notice_dir
        "${CMAKE_INSTALL_PREFIX}/${KDE_INSTALL_DATADIR}/licenses/javelinmail/translations")
endif()
target_compile_definitions(javelin_daemon_core
    PRIVATE JAVELIN_ICON_THEME_PATH="${_local_icon_theme_dir}"
)
if(JAVELIN_ENABLE_LOCAL_DATA_INSTALL)
    set(_install_data_stamp "${CMAKE_CURRENT_BINARY_DIR}/install_data.stamp")
    add_custom_command(
        OUTPUT "${_install_data_stamp}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_local_kxmlgui_dir}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${PROJECT_SOURCE_DIR}/res/javelinmailui.rc"
            "${_local_kxmlgui_dir}/javelinmailui.rc"
        # KF6 resolves application XMLGUI resources below share/kxmlgui.  Some
        # KDEInstallDirs versions still report the historical kxmlgui5 path,
        # so keep the configured install copy and also populate the runtime
        # lookup location used by KXmlGuiWindow.
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_local_kxmlgui_runtime_dir}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${PROJECT_SOURCE_DIR}/res/javelinmailui.rc"
            "${_local_kxmlgui_runtime_dir}/javelinmailui.rc"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_local_knotifyrc_dir}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${PROJECT_SOURCE_DIR}/res/javelinmail.notifyrc"
            "${_local_knotifyrc_dir}/javelinmail.notifyrc"
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "${_local_icon_theme_dir}/hicolor/scalable/apps"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${PROJECT_SOURCE_DIR}/res/icon.svg"
            "${_local_icon_theme_dir}/hicolor/scalable/apps/javelinmail.svg"
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "${CMAKE_INSTALL_PREFIX}/${KDE_INSTALL_DATADIR}/javelinmail/models/fasttext"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${PROJECT_SOURCE_DIR}/res/models/fasttext"
            "${CMAKE_INSTALL_PREFIX}/${KDE_INSTALL_DATADIR}/javelinmail/models/fasttext"
        COMMAND ${CMAKE_COMMAND} -E touch "${_install_data_stamp}"
        DEPENDS
            "${PROJECT_SOURCE_DIR}/res/javelinmailui.rc"
            "${PROJECT_SOURCE_DIR}/res/javelinmail.notifyrc"
            "${PROJECT_SOURCE_DIR}/res/icon.svg"
            "${PROJECT_SOURCE_DIR}/res/models/fasttext/LICENSE"
            "${JAVELIN_FASTTEXT_SOURCE_MODEL_PATH}"
            "${PROJECT_SOURCE_DIR}/res/models/fasttext/README.md"
        COMMENT "Installing data files to local prefix"
        VERBATIM
    )
    add_custom_target(install_data DEPENDS "${_install_data_stamp}")
endif()

if(JAVELIN_ENABLE_LOCAL_DATA_INSTALL AND JAVELIN_ENABLE_BERGAMOT_TRANSLATION)
    set(_install_translation_data_stamp
        "${CMAKE_CURRENT_BINARY_DIR}/install_translation_data.stamp")
    add_custom_command(
        OUTPUT "${_install_translation_data_stamp}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_local_ssplit_prefix_dir}"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${_ssplit_prefix_source_dir}"
            "${_local_ssplit_prefix_dir}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_local_translation_notice_dir}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${JAVELIN_BERGAMOT_SOURCE_DIR}/LICENSE"
            "${_local_translation_notice_dir}/Mozilla-Translations-MPL-2.0.txt"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${JAVELIN_BERGAMOT_SOURCE_DIR}/inference/3rd_party/ssplit-cpp/LICENSE.md"
            "${_local_translation_notice_dir}/ssplit-cpp-LICENSE.md"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${JAVELIN_BERGAMOT_SOURCE_DIR}/inference/marian-fork/LICENSE.md"
            "${_local_translation_notice_dir}/Marian-LICENSE.md"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${PROJECT_SOURCE_DIR}/res/models/translations/manifest-v1.json"
            "${_local_translation_notice_dir}/manifest-v1.json"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${PROJECT_SOURCE_DIR}/res/models/translations/README.md"
            "${_local_translation_notice_dir}/README.md"
        COMMAND ${CMAKE_COMMAND} -E touch "${_install_translation_data_stamp}"
        DEPENDS
            "${JAVELIN_BERGAMOT_SOURCE_DIR}/LICENSE"
            "${JAVELIN_BERGAMOT_SOURCE_DIR}/inference/3rd_party/ssplit-cpp/LICENSE.md"
            "${JAVELIN_BERGAMOT_SOURCE_DIR}/inference/marian-fork/LICENSE.md"
            "${PROJECT_SOURCE_DIR}/res/models/translations/manifest-v1.json"
            "${PROJECT_SOURCE_DIR}/res/models/translations/README.md"
        COMMENT "Installing local translation resources"
        VERBATIM
    )
    add_custom_target(install_translation_data
                      DEPENDS "${_install_translation_data_stamp}")
endif()

if(JAVELIN_ENABLE_LOCAL_DATA_INSTALL)
    add_dependencies(javelin install_data)
    add_dependencies(javelind install_data)
    if(JAVELIN_ENABLE_BERGAMOT_TRANSLATION)
        add_dependencies(javelin install_translation_data)
    endif()
endif()

file(GLOB_RECURSE JAVELIN_ALL_FORMAT_FILES CONFIGURE_DEPENDS
    "${PROJECT_SOURCE_DIR}/src/*.cpp"
    "${PROJECT_SOURCE_DIR}/src/*.h"
    "${PROJECT_SOURCE_DIR}/tests/*.cpp"
    "${PROJECT_SOURCE_DIR}/tests/*.h"
)
javelin_add_format_targets(${JAVELIN_ALL_FORMAT_FILES})

include(cmake/CheckCoroutineOwnership.cmake)

if(BUILD_TESTING)
    add_subdirectory(tests)
endif()

install(TARGETS javelin javelind
    BUNDLE DESTINATION .
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
)

if(JAVELIN_INSTALL_SYSTEMD_USER_SERVICE)
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/javelind.service"
        DESTINATION ${KDE_INSTALL_LIBDIR}/systemd/user
    )
endif()

install(FILES res/javelinmailui.rc
    DESTINATION ${KDE_INSTALL_KXMLGUIDIR}/javelinmail
)
install(FILES res/vendor/darkreader/LICENSE
    DESTINATION ${KDE_INSTALL_DATADIR}/licenses/javelinmail/darkreader
)

install(DIRECTORY res/models/fasttext/
    DESTINATION ${KDE_INSTALL_DATADIR}/javelinmail/models/fasttext
)

if(JAVELIN_ENABLE_BERGAMOT_TRANSLATION)
    install(DIRECTORY "${_ssplit_prefix_source_dir}/"
        DESTINATION ${KDE_INSTALL_DATADIR}/javelinmail/models/ssplit
    )
    install(FILES
        "${JAVELIN_BERGAMOT_SOURCE_DIR}/LICENSE"
        DESTINATION ${KDE_INSTALL_DATADIR}/licenses/javelinmail/translations
        RENAME Mozilla-Translations-MPL-2.0.txt
    )
    install(FILES
        "${JAVELIN_BERGAMOT_SOURCE_DIR}/inference/3rd_party/ssplit-cpp/LICENSE.md"
        DESTINATION ${KDE_INSTALL_DATADIR}/licenses/javelinmail/translations
        RENAME ssplit-cpp-LICENSE.md
    )
    install(FILES
        "${JAVELIN_BERGAMOT_SOURCE_DIR}/inference/marian-fork/LICENSE.md"
        DESTINATION ${KDE_INSTALL_DATADIR}/licenses/javelinmail/translations
        RENAME Marian-LICENSE.md
    )
    install(FILES
        res/models/translations/manifest-v1.json
        res/models/translations/README.md
        DESTINATION ${KDE_INSTALL_DATADIR}/licenses/javelinmail/translations
    )
endif()

install(FILES res/javelinmail.desktop
    DESTINATION ${KDE_INSTALL_APPDIR}
)

install(FILES res/javelinmail.notifyrc
    DESTINATION ${KDE_INSTALL_KNOTIFYRCDIR}
)

install(FILES res/app.javelin.JavelinMail.metainfo.xml
    DESTINATION ${KDE_INSTALL_METAINFODIR}
)

install(FILES res/icon.svg
    DESTINATION ${KDE_INSTALL_ICONDIR}/hicolor/scalable/apps
    RENAME javelinmail.svg
)

qt_generate_deploy_app_script(
    TARGET javelin
    OUTPUT_SCRIPT deploy_script
    NO_UNSUPPORTED_PLATFORM_ERROR
)
if(WIN32 OR APPLE)
    install(SCRIPT ${deploy_script})
endif()
