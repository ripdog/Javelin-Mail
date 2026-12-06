if(BUILD_TESTING)
    # Test-only protocol adapter. It deliberately is not part of the production protocol library.
    add_library(javelin_protocol_test_support STATIC)
    javelin_target_sources(javelin_protocol_test_support FILES
        src/protocol/InProcessEndpoint.cpp
        src/protocol/InProcessEndpoint.h
    )
    target_link_libraries(javelin_protocol_test_support PUBLIC javelin_protocol)
    javelin_set_project_warnings(javelin_protocol_test_support)
    javelin_enable_static_analysis(javelin_protocol_test_support)
    javelin_enable_sanitizers(javelin_protocol_test_support)
endif()

add_library(javelin_protocol STATIC)
javelin_target_sources(javelin_protocol DIRECTORIES src/protocol)
target_include_directories(javelin_protocol PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
)
target_link_libraries(javelin_protocol PUBLIC Qt::Core Qt::Network glaze::glaze)
javelin_set_project_warnings(javelin_protocol)
javelin_enable_static_analysis(javelin_protocol)
javelin_enable_sanitizers(javelin_protocol)
