if(NOT WIN32 OR NOT MSVC)
    message(FATAL_ERROR "BUILD_VIBEPOLLO_RDS_PROVIDER requires MSVC and a Windows SDK with wtsprotocol.h")
endif()

add_library(VibepolloRdsProvider SHARED
        connection.cpp
        dll_main.cpp
        exports.def
        listener.cpp
        log.cpp
        manager.cpp
        term_input.cpp)
target_compile_definitions(VibepolloRdsProvider PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_features(VibepolloRdsProvider PRIVATE cxx_std_20)
target_link_libraries(VibepolloRdsProvider PRIVATE
        libvirtualdisplay::driver advapi32 cfgmgr32 ole32 swdevice)

install(TARGETS VibepolloRdsProvider RUNTIME DESTINATION provider)
install(FILES THIRD_PARTY_NOTICES.md DESTINATION provider)
