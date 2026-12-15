set(P ../../../main/plugins)
idf_component_register(SRCS ${P}/compulink/compulink.cpp ${P}/compulink/cl_decode.cpp ${P}/compulink/cl_logic.cpp ../../tp_runtime.cpp
                       INCLUDE_DIRS ${P} ${P}/compulink)
