add_executable(main
    src/main.cpp
)

target_link_libraries(main PRIVATE
    ppcpp_static
)
