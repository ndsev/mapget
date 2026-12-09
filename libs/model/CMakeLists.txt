project(mapget-model CXX)

add_library(mapget-model STATIC
  include/mapget/model/stringpool.h
  include/mapget/model/layer.h
  include/mapget/model/memory.h
  include/mapget/model/featuremodellayer.h
  include/mapget/model/featurelayer.h
  include/mapget/model/subsetlayer.h
  include/mapget/model/featurelayer-filter.h
  include/mapget/model/geojson-import.h
  include/mapget/model/json-compare.h
  include/mapget/model/layerschema.h
  include/mapget/model/mapschema.h
  include/mapget/model/featureidentity.h
  include/mapget/model/featureschema.h
  include/mapget/model/info.h
  include/mapget/model/display-labels.h
  include/mapget/model/coverage.h
  include/mapget/model/feature.h
  include/mapget/model/attr.h
  include/mapget/model/attrpoint.h
  include/mapget/model/attrlayer.h
  include/mapget/model/tileid.h
  include/mapget/model/featureid.h
  include/mapget/model/stream.h
  include/mapget/model/relation.h
  include/mapget/model/incoming-relations.h
  include/mapget/model/point.h
  include/mapget/model/pointseries.h
  include/mapget/model/shapepoint.h
  include/mapget/model/pointcloud-sampler.h
    include/mapget/model/pointcloud-geometry.h
  include/mapget/model/pointnode.h
  include/mapget/model/geometry-data.h
  include/mapget/model/geometry.h
  include/mapget/model/simfilgeometry.h
  include/mapget/model/simfilexpressioncache.h
  include/mapget/model/simfilutil.h
  include/mapget/model/sourcedata.h
  include/mapget/model/sourcedatalayer.h
  include/mapget/model/sourceinfo.h
  include/mapget/model/sourcedatareference.h
  include/mapget/model/validity-data.h
  include/mapget/model/validity.h
  include/mapget/model/hash.h

  src/stringpool.cpp
  src/partitionid.cpp
  src/layer.cpp
  src/memory.cpp
  src/featuremodellayer.cpp
  src/featurelayer.cpp
  src/subsetlayer.cpp
  src/featurelayer-filter.cpp
  src/incoming-relations.cpp
  src/geojson-import.cpp
  src/json-compare.cpp
  src/layerschema.cpp
  src/layerschema-search.cpp
  src/mapschema-pointseries.cpp
  src/mapschema.cpp
  src/mapschema-descriptor.cpp
  src/mapschema-query.cpp
  src/mapschema-json.cpp
  src/mapschema-metadata.cpp
  src/mapschema-native.cpp
  src/featureidentity.cpp
  src/info.cpp
  src/display-labels.cpp
  src/coverage.cpp
  src/feature.cpp
  src/attr.cpp
  src/attribute-validity-view.cpp
  src/attrpoint.cpp
  src/attrlayer.cpp
  src/featureid.cpp
  src/relation.cpp
  src/stream.cpp
  src/geometry.cpp
  src/shapepoint.cpp
  src/shapepoint-axis.cpp
  src/shapepoint-series.cpp
  src/shapepoint-sampling.cpp
  src/shapepoint-context.cpp
  src/point.cpp
  src/pointnode.cpp
  src/simfilgeometry.cpp
  src/simfilexpressioncache.cpp
  src/sourcedata.cpp
  src/sourcedatalayer.cpp
  src/sourcedatareference.cpp
  src/validity.cpp)

target_include_directories(mapget-model
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${MAPGET_INSTALL_INCLUDEDIR}>
  PRIVATE
    include/mapget/model)

target_link_libraries(mapget-model
  PUBLIC
    glm::glm
    mapget-log
    ndsmath::ndsmath
    sfl::sfl
    Bitsery::bitsery
    simfil::simfil
    tl::expected
    nlohmann_json::nlohmann_json
    nlohmann_json_schema_validator)

target_link_libraries(mapget-model PRIVATE picosha2)

if (MSVC)
  target_compile_definitions(mapget-model
    PRIVATE
      _CRT_SECURE_NO_WARNINGS)

  set_target_properties(mapget-model PROPERTIES
    WINDOWS_EXPORT_ALL_SYMBOLS ON)
endif()

if (WITH_COVERAGE)
  append_coverage_compiler_flags_to_target(mapget-model)
endif()

install(TARGETS mapget-model)
install(DIRECTORY include/mapget/model
  DESTINATION ${MAPGET_INSTALL_INCLUDEDIR})
