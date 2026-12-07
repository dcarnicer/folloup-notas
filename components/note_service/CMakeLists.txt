idf_component_register(
    SRCS "note_service.cpp"
    INCLUDE_DIRS "include"
    REQUIRES json local_ai_service recording_archive_service task_config
)
target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)
