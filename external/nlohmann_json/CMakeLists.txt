# Vendored nlohmann/json (MIT), header only; used by hbacli. A SYSTEM include, so its own warnings
# stay out of the first-party warning level. Added for HBA-0071 (CMake build).

add_library(nlohmann_json INTERFACE)
target_include_directories(nlohmann_json SYSTEM INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
