# Save data commits: the guest's view against a model, and a stop before every change to a host file.
add_executable(test_save_transactions save_transactions.cpp
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/save_backup.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/save_file.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/save_journal.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/save_transaction.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/vfs/vfs.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader/core/file_sys/vfs/vfs_real.cpp")
target_include_directories(test_save_transactions PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-loader" "${CMAKE_SOURCE_DIR}/external/fmt/include")
target_link_libraries(test_save_transactions PRIVATE nxemu_test_support yuzu_common common fmt::fmt minizip::minizip zstd::zstd Threads::Threads)
nxemu_unit_test(test_save_transactions LINUX)
