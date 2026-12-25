
add_library(epocio
        include/vfs/journal.h
        include/vfs/rpkg_archive.h
        include/vfs/vfs.h
        src/journal.cpp
        src/rpkg_archive.cpp
        src/vfs.cpp)

target_include_directories(epocio PUBLIC include)

target_link_libraries(epocio PUBLIC common)
target_link_libraries(epocio PRIVATE
        epocmem epocloader)
