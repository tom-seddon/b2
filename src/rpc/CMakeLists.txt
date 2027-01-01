set(S src)
set(I include/rpc)

add_library(rpc_lib
  ${S}/rpc.cpp ${I}/rpc.h
  ${S}/RPCServer.cpp ${I}/RPCServer.h ${I}/RPCServer.inl
  ${S}/rpc_client.cpp ${I}/rpc_client.h
  ${S}/rpc_internal.cpp ${S}/rpc_internal.h
)
b2_target_boilerplate(rpc_lib SANITIZERS)
target_include_directories(rpc_lib PUBLIC include)
target_link_libraries(rpc_lib PUBLIC shared_lib nlohmann_json::nlohmann_json)
target_link_libraries(rpc_lib PRIVATE ${LibUV_LIBRARIES})

add_subdirectory(tests)
