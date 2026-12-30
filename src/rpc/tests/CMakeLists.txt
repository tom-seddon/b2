add_executable(test_rpc test_rpc.cpp)
b2_target_boilerplate(test_rpc SANITIZERS)
target_link_libraries(test_rpc PRIVATE shared_lib rpc_lib)
add_test(
  NAME http/test_rpc
  COMMAND $<TARGET_FILE:test_rpc>)
