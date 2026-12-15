set(P ../../../main/plugins)
idf_component_register(SRCS ${P}/spoken/spoken.cpp ../../tp_runtime.cpp INCLUDE_DIRS ${P})
# providers left out to measure what each one costs: idf.py -DSPK_DEFS="SPK_OPENAI=0;SPK_CUSTOM=0" build
if(DEFINED SPK_DEFS)
  target_compile_definitions(${COMPONENT_LIB} PRIVATE ${SPK_DEFS})
endif()
