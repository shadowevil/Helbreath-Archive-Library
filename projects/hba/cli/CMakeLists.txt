# hbacli - the command-line front end to hb::hba. Same source and settings as hbacli.vcxproj. On
# Windows its entry point is wmain (UTF-16 arguments), elsewhere main.

add_executable(hbacli main.cpp)
hba_first_party_options(hbacli)
target_include_directories(hbacli PRIVATE ${PROJECT_SOURCE_DIR}/projects) # shared/util, hba/src/durable_file.h
target_link_libraries(hbacli PRIVATE hb::hba zstd nlohmann_json)
