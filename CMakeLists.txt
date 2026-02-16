cmake_minimum_required(VERSION 3.10.2)

project(px4_paramsync LANGUAGES CXX)

# Prefer vendored MAVSDK if present.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/MAVSDK/build")
    list(PREPEND CMAKE_PREFIX_PATH "${CMAKE_CURRENT_SOURCE_DIR}/MAVSDK/build")
endif()

find_package(MAVSDK REQUIRED)
find_package(CURL REQUIRED)
find_package(X11 REQUIRED)

add_executable(flight_controller
    src/main_controller.cpp
    src_controller/param_update.cpp
    src_shared/snapshot_utils.cpp
    src_shared/hash_utils.cpp
)

target_compile_features(flight_controller PRIVATE cxx_std_17)

target_include_directories(flight_controller PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(flight_controller
    PRIVATE MAVSDK::mavsdk
)

add_executable(web_scraper_companion
    src/main_scraper.cpp
    src_scraper/web_scraper.cpp
    src_shared/snapshot_utils.cpp
    src_shared/hash_utils.cpp
)

add_executable(main_tester
    src/main_tester.cpp
    src_tester/param_sync_monitor.cpp
    src_controller/param_update.cpp
    src_scraper/web_scraper.cpp
    src_shared/snapshot_utils.cpp
    src_shared/hash_utils.cpp
)

target_compile_features(web_scraper_companion PRIVATE cxx_std_17)
target_compile_features(main_tester PRIVATE cxx_std_17)

target_include_directories(web_scraper_companion PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_include_directories(main_tester PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${X11_INCLUDE_DIR}
)

target_link_libraries(web_scraper_companion
    PRIVATE MAVSDK::mavsdk
    PRIVATE CURL::libcurl
)

target_link_libraries(main_tester
    PRIVATE MAVSDK::mavsdk
    PRIVATE CURL::libcurl
    PRIVATE ${X11_LIBRARIES}
)

if(MSVC)
    target_compile_options(flight_controller PRIVATE /W2)
    target_compile_options(web_scraper_companion PRIVATE /W2)
    target_compile_options(main_tester PRIVATE /W2)
else()
    target_compile_options(flight_controller PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(web_scraper_companion PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(main_tester PRIVATE -Wall -Wextra -Wpedantic)
endif()
