# Recording and replay of inputs: the file, and a recorded session against its replay.
add_executable(test_input_movie input_movie.cpp
    "${CMAKE_SOURCE_DIR}/src/nxemu-os/hid_core/movie/movie_file.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-os/hid_core/movie/movie_session.cpp"
    "${CMAKE_SOURCE_DIR}/src/nxemu-os/hid_core/movie/movie_text.cpp")
target_include_directories(test_input_movie PRIVATE "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/nxemu-os")
target_link_libraries(test_input_movie PRIVATE nxemu_test_support Threads::Threads)
nxemu_unit_test(test_input_movie LINUX)
