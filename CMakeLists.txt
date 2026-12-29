cmake_minimum_required(VERSION 3.21)
project(
    aegir
    VERSION 0.7.1
    DESCRIPTION "Phlex-based simulation framework for the SHiP experiment"
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(
    AEGIR_ENABLE_TRACE
    "Emit Chrome Trace Event JSON from the Geant4 module for profiling"
    OFF
)

option(
    AEGIR_TLS_INITIAL_EXEC
    "Compile the dlopened geant4_module with -ftls-model=initial-exec (relies on the loader's surplus static TLS; disable if plugin loading fails with 'cannot allocate memory in static TLS block')"
    ON
)

# Dependencies. The installed aegirConfig.cmake asks for data-model and phlex
# too, with the same versions, set once here.
set(AEGIR_SHIPDATAMODEL_VERSIONS 0.7...<0.8)
set(AEGIR_PHLEX_VERSION 0.4.1)
find_package(SHiPDataModel ${AEGIR_SHIPDATAMODEL_VERSIONS} REQUIRED)
find_package(SHiPFieldService 0.6.1...<0.7 REQUIRED COMPONENTS G4Adapter MapIO)

find_package(spdlog REQUIRED)
find_package(TBB REQUIRED)
find_package(phlex ${AEGIR_PHLEX_VERSION} REQUIRED)
find_package(
    ROOT
    6.42
    REQUIRED
    COMPONENTS Core RIO Tree Hist MathCore ROOTNTuple
)
find_package(Geant4 11.5 REQUIRED)

find_package(Boost REQUIRED COMPONENTS json)

# Pythia8 has no CMake config; create an imported target from pythia8-config
find_program(PYTHIA8_CONFIG pythia8-config REQUIRED)
execute_process(
    COMMAND ${PYTHIA8_CONFIG} --libdir
    OUTPUT_VARIABLE PYTHIA8_LIBDIR
    OUTPUT_STRIP_TRAILING_WHITESPACE
    COMMAND_ERROR_IS_FATAL ANY
)
execute_process(
    COMMAND ${PYTHIA8_CONFIG} --includedir
    OUTPUT_VARIABLE PYTHIA8_INCLUDEDIR
    OUTPUT_STRIP_TRAILING_WHITESPACE
    COMMAND_ERROR_IS_FATAL ANY
)
set(PYTHIA8_LIBRARY
    "${PYTHIA8_LIBDIR}/libpythia8${CMAKE_SHARED_LIBRARY_SUFFIX}"
)
if(NOT PYTHIA8_LIBDIR OR NOT EXISTS "${PYTHIA8_LIBRARY}")
    message(
        FATAL_ERROR
        "pythia8-config --libdir returned '${PYTHIA8_LIBDIR}', but '${PYTHIA8_LIBRARY}' does not exist"
    )
endif()
if(NOT PYTHIA8_INCLUDEDIR OR NOT IS_DIRECTORY "${PYTHIA8_INCLUDEDIR}")
    message(
        FATAL_ERROR
        "pythia8-config --includedir returned '${PYTHIA8_INCLUDEDIR}', which is not a directory"
    )
endif()
add_library(Pythia8::Pythia8 SHARED IMPORTED)
set_target_properties(
    Pythia8::Pythia8
    PROPERTIES
        IMPORTED_LOCATION "${PYTHIA8_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${PYTHIA8_INCLUDEDIR}"
)

find_path(Random123_INCLUDE_DIR Random123/philox.h REQUIRED)
find_package(SHiPRandom 0.4 REQUIRED)

# SHiP::geometry_thread(), GeometryService::sharedFromFile and
# Geant4Geometry::of are shared between geant4_module and any other Geant4
# geometry user (e.g. aegir-genie's GENIE source), see aegir-genie issue #11.
# 0.7 split the Geant4 part into the G4 component; the GeoModel component is
# for the copy-number test, which builds its world in memory.
find_package(
    SHiPGeometryService
    0.7...<0.8
    CONFIG
    REQUIRED
    COMPONENTS G4 GeoModel
)
# GeoModelIO's GeoModelDBManager and GeoModelWrite, which the GeoModel
# copy-number test writes its .db file with.
find_package(GeoModelIO CONFIG REQUIRED)

# Declare a Phlex plugin built from src/<name>.cpp: create the MODULE library,
# link phlex::module plus the given LIBS, add any INCLUDES, apply the trace
# define when TRACE is set, and record the target for install.
# Note: ${Geant4_LIBRARIES} already expands to the exported Geant4:: imported
# targets, so callers link those directly through it.
function(aegir_add_plugin name)
    cmake_parse_arguments(ARG "TRACE" "" "LIBS;INCLUDES" ${ARGN})
    add_library(${name} MODULE src/${name}.cpp)
    target_link_libraries(${name} PRIVATE phlex::module ${ARG_LIBS})
    if(ARG_INCLUDES)
        target_include_directories(${name} PRIVATE ${ARG_INCLUDES})
    endif()
    if(ARG_TRACE AND AEGIR_ENABLE_TRACE)
        target_compile_definitions(${name} PRIVATE AEGIR_ENABLE_TRACE)
    endif()
    set_property(GLOBAL APPEND PROPERTY AEGIR_PLUGIN_TARGETS ${name})
endfunction()

aegir_add_plugin(
    particle_gun_source
    LIBS SHiP::DataModel SHiP::Units spdlog::spdlog SHiP::Random
)

aegir_add_plugin(
    sim_output_module
    LIBS
        SHiP::DataModel
        SHiP::DataModelIO
        ROOT::Hist
        ROOT::RIO
        ROOT::ROOTHistUtil
        ROOT::ROOTNTuple
        spdlog::spdlog
        Boost::json
)
target_compile_definitions(
    sim_output_module
    PRIVATE AEGIR_VERSION="${PROJECT_VERSION}"
)

aegir_add_plugin(
    geometry_builtin_provider
    LIBS phlex::resource SHiP::DataModel SHiP::Units ${Geant4_LIBRARIES}
    INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src
)

aegir_add_plugin(
    geometry_gdml_provider
    LIBS phlex::resource SHiP::DataModel ${Geant4_LIBRARIES}
    INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src
)

aegir_add_plugin(
    geometry_geomodel_provider
    LIBS
        phlex::resource
        SHiP::DataModel
        ${Geant4_LIBRARIES}
        SHiP::GeometryServiceG4
    INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src
)

aegir_add_plugin(
    geant4_module
    LIBS
        SHiP::DataModel
        SHiP::Units
        ${Geant4_LIBRARIES}
        spdlog::spdlog
        TBB::tbb
        SHiP::FieldService
        SHiP::FieldServiceG4Adapter
        SHiP::GeometryServiceG4
    INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src ${Random123_INCLUDE_DIR}
    TRACE
)
# The plugin is dlopened, so its thread_local hit buffers default to the
# global-dynamic TLS model (__tls_get_addr on every sensitive-detector
# call). initial-exec claims static TLS space instead; glibc reserves
# surplus for dlopened objects. If plugin loading ever fails with
# "cannot allocate memory in static TLS block", configure with
# -DAEGIR_TLS_INITIAL_EXEC=OFF.
if(AEGIR_TLS_INITIAL_EXEC)
    target_compile_options(geant4_module PRIVATE -ftls-model=initial-exec)
endif()

aegir_add_plugin(field_map_provider LIBS phlex::resource SHiP::FieldServiceMapIO)
aegir_add_plugin(field_null_provider LIBS phlex::resource SHiP::FieldService)

aegir_add_plugin(
    pythia8_source
    LIBS SHiP::DataModel SHiP::Units Pythia8::Pythia8 spdlog::spdlog
        SHiP::Random
)

aegir_add_plugin(
    fixed_target_source
    LIBS SHiP::DataModel SHiP::Units Pythia8::Pythia8 spdlog::spdlog
        SHiP::Random
)

aegir_add_plugin(
    file_source
    LIBS SHiP::DataModel ROOT::ROOTNTuple ROOT::RIO spdlog::spdlog
    INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src
)

aegir_add_plugin(
    genie_reader_source
    LIBS SHiP::DataModel SHiP::Units ROOT::RIO ROOT::Tree
)

aegir_add_plugin(
    eventcalc_source
    LIBS SHiP::DataModel SHiP::Units
    INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src
)

aegir_add_plugin(
    beam_spot_module
    LIBS SHiP::DataModel SHiP::Units SHiP::Random spdlog::spdlog
    INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src
)

aegir_add_plugin(
    beam_file_source
    LIBS SHiP::DataModel SHiP::Units ROOT::RIO ROOT::Tree ROOT::EG spdlog::spdlog
    INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src
)

# Standalone Pythia8 benchmark (no Phlex dependency)
add_executable(pythia8_benchmark benchmarks/pythia8_benchmark.cpp)
target_link_libraries(pythia8_benchmark PRIVATE Pythia8::Pythia8 SHiP::Units)
target_include_directories(
    pythia8_benchmark
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
)

# Install
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

get_property(PLUGIN_TARGETS GLOBAL PROPERTY AEGIR_PLUGIN_TARGETS)
install(TARGETS ${PLUGIN_TARGETS} LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(TARGETS pythia8_benchmark RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY workflows/ DESTINATION share/aegir/workflows)

# The generator-source helper, for event-generator plugins built outside
# aegir (e.g. aegir-genie): find_package(aegir), link aegir::source_helper
# and #include <aegir/mc_particle_source.hpp>.
add_library(aegir_source_helper INTERFACE)
add_library(aegir::source_helper ALIAS aegir_source_helper)
set_target_properties(aegir_source_helper PROPERTIES EXPORT_NAME source_helper)
target_include_directories(
    aegir_source_helper
    INTERFACE $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
target_link_libraries(
    aegir_source_helper
    INTERFACE phlex::module SHiP::DataModel
)
install(
    FILES src/mc_particle_source.hpp
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/aegir
)
install(TARGETS aegir_source_helper EXPORT aegirTargets)
install(
    EXPORT aegirTargets
    NAMESPACE aegir::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/aegir
)
configure_package_config_file(
    cmake/aegirConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/aegirConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/aegir
)
# 0.x: a minor release may change the helper's interface.
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/aegirConfigVersion.cmake
    COMPATIBILITY SameMinorVersion
)
install(
    FILES
        ${CMAKE_CURRENT_BINARY_DIR}/aegirConfig.cmake
        ${CMAKE_CURRENT_BINARY_DIR}/aegirConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/aegir
)

# Tests
enable_testing()

# Determinism: same seed -> identical generator output. Runs the gun workflow
# twice and compares validation histograms. Relies on PHLEX_PLUGIN_PATH being
# set (activate.sh does this under `pixi run`).
add_test(
    NAME determinism
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/determinism.sh
)

# Installed config: install aegir into a scratch prefix and build a project
# against it with find_package(aegir), as aegir-genie does. The project gets
# this build's search settings: the data-model and phlex configs found here,
# and CMAKE_PREFIX_PATH, colon-separated so that it stays one argument.
string(REPLACE ";" ":" AEGIR_TEST_PREFIX_PATH "${CMAKE_PREFIX_PATH}")
add_test(
    NAME installed_config
    COMMAND
        ${CMAKE_CURRENT_SOURCE_DIR}/scripts/installed_config.sh
        ${CMAKE_BINARY_DIR} ${CMAKE_CXX_COMPILER} ${CMAKE_GENERATOR}
        ${SHiPDataModel_DIR} ${phlex_DIR} "${AEGIR_TEST_PREFIX_PATH}"
)

# Render: every workflow in workflows/ evaluates with jsonnet. Most of them are
# not run by any other test.
add_test(
    NAME render_workflows
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/render_workflows.sh
)

# Exhaustion: the parallel Pythia8 source must throw, not emit empty events,
# when the driver requests more events than its configured num_events.
add_test(
    NAME pythia_exhaustion
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/pythia_exhaustion.sh
)

# file_source round-trip: write an RNTuple, read it back through file_source +
# Geant4, and check the count helper, read-all, the skip offset, the
# re-simulation, and the errors for a missing or non-MCParticle product.
add_test(
    NAME file_source_roundtrip
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/file_source_roundtrip.sh
)

# Event header round-trip: file_source must publish the header stored in the
# input, and fall back to the unweighted default for a file written before the
# event_header field existed. Reads back via mc_only, so no Geant4.
add_test(
    NAME event_header_roundtrip
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/event_header_roundtrip.sh
)

# Per-particle weights: each SimParticle carries the weight of the input
# MCParticle it descends from.
add_test(
    NAME particle_weight
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/particle_weight.sh
)

# beam_file_source: a small file in the layout of the BDSIM beam-line files is
# read back via mc_only (no Geant4); checks the unit conversion, the weight in
# the event header, the offsets, the tree lookup and the errors.
add_test(
    NAME beam_file_source
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/beam_file_source.sh
)

# beam_spot_module: gun events moved by the beam_spot transform land where the
# model puts them (fixed shift, sweep against spill time, spot moments,
# angles), reproducibly per seed, with clean errors for bad settings.
add_test(
    NAME beam_spot
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/beam_spot.sh
)

# Physics-list failure: an unknown physics_list must fail cleanly (catchable
# error, no abort) even when concurrent init retries race on std::call_once.
add_test(
    NAME physics_list_failure
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/physics_list_failure.sh
)

# Radioactive decay: with radioactive_decay: false, no decays after 1 ms, and
# everything else unchanged.
add_test(
    NAME radioactive_decay
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/radioactive_decay.sh
)

# Geometry provider path validation: missing GDML files fail cleanly at config
# time, and GeoModel DB fallback only consults SHIPGEOMETRY_ROOT when set and
# non-empty.
add_test(
    NAME geometry_provider_validation
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/geometry_provider_validation.sh
)

# GDML geometry: tests/data/target_planes.gdml, the builtin geometry written
# as GDML, gives the same events as the builtin geometry, and the
# gun_st_gdml example that loads it runs.
add_test(
    NAME gdml_geometry
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/gdml_geometry.sh
)

# Sensitive volumes: an entry that labels no volume (its pattern matches none,
# or an earlier entry takes all its volumes) must fail with a clear error, and
# a list whose every entry labels a volume must still run.
add_test(
    NAME sensitive_volumes_unmatched
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/sensitive_volumes_unmatched.sh
)

# Generator stage: the generator products carry the job's stage, including a
# `phlex --stage` override. stage_probe is a test-only plugin (not installed)
# that requires them from a given stage.
add_library(stage_probe MODULE tests/stage_probe.cpp)
target_link_libraries(stage_probe PRIVATE phlex::module SHiP::DataModel)
add_test(
    NAME generator_stage
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/generator_stage.sh
)

# Writer pool: many threads share few fill contexts with tiny clusters; no
# event may be lost or duplicated (issue #77).
add_test(
    NAME writer_pool
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/writer_pool.sh
)

# EventCalc source: the parser test links no Phlex, so this drives the plugin
# itself — full read, exhaustion error, first_entry offset.
add_test(
    NAME eventcalc_source
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/eventcalc_source_check.sh
)

# EventCalc parser: a fixture covering padded rows, lines that are not decays
# and a truncated last row, read as it is and from a CRLF copy the test
# writes. The parser links only the header-only unit vocabulary: no Phlex,
# ROOT or Geant4.
add_executable(test_eventcalc_reader tests/test_eventcalc_reader.cpp)
target_include_directories(
    test_eventcalc_reader
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_eventcalc_reader PRIVATE SHiP::Units)
add_test(
    NAME eventcalc_reader
    COMMAND
        test_eventcalc_reader
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/eventcalc_sample.dat
        ${CMAKE_CURRENT_BINARY_DIR}/eventcalc_sample_crlf.dat
)

# Provenance: the job record written next to the events RNTuple, with event
# counts for complete, filtered and early-stopping jobs.
add_test(
    NAME provenance
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/provenance.sh
)

# Field deflection: a generated 0.5 T map goes through field_map_provider and
# the muon must follow the analytic circle (needs field-service-tools).
add_test(
    NAME field_deflection
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/field_deflection.sh
)

# Thread independence: the Pythia-based generators write the same events at
# -j 1 and -j 8 for a fixed seed (issue #133).
add_test(
    NAME thread_independence
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/thread_independence.sh
)

# Generator status: only HepMC status-1 (final-state) entries become Geant4
# primaries; decayed and beam entries are skipped unless track_all_primaries.
add_test(
    NAME generator_status
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/generator_status.sh
)
# Energy cut: secondaries created below the threshold are dropped before they
# are tracked, so none of them shows up among the recorded particles.
add_test(
    NAME energy_cut
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/energy_cut.sh
)

# Scoring planes: neutrinos and muons fired through planes placed in the
# builtin geometry are recorded where the geometry says they cross, the
# killing plane stops them, and bad plane configurations fail cleanly.
add_test(
    NAME scoring_planes
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/scoring_planes.sh
)

# Merged hits: sd_mode 'merged' writes one hit per track and placement, with
# the summed deposit of the steps sd_mode 'scoring' writes one hit each for;
# with merge_across_tracks, one hit per placement, named after the track with
# the largest deposit and the same at -j 1 and -j 4. An unknown sd_mode, or
# merge_across_tracks without sd_mode 'merged', stops the job.
add_test(
    NAME merged_hits
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/merged_hits.sh
)

# Plane particles: the replay record of a recording scoring plane holds each
# recorded track once with status 1, and its full ancestry as history, built
# here from a hand-made event without Geant4.
add_executable(plane_particles_test tests/plane_particles_test.cpp)
target_link_libraries(plane_particles_test PRIVATE SHiP::DataModel SHiP::Units)
target_include_directories(
    plane_particles_test
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
)
add_test(NAME plane_particles COMMAND plane_particles_test)

# Sensitive volumes: each sensitive_volumes entry gets the right detector id,
# and bad entries are rejected when the configuration is read.
add_executable(sensitive_volumes_test tests/sensitive_volumes_test.cpp)
target_link_libraries(
    sensitive_volumes_test
    PRIVATE SHiP::DataModel phlex::configuration
)
target_include_directories(
    sensitive_volumes_test
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
)
add_test(NAME sensitive_volumes COMMAND sensitive_volumes_test)

# GeoModel copy numbers: what a hit's touchable reads at each depth after the
# GeoModel->Geant4 conversion, for the identifier patterns the SHiP geometry
# uses, converted from the tree and through a .db file, and that
# check_id_depths() catches an id_depth that cannot tell the straws apart.
add_executable(geomodel_copy_number_test tests/geomodel_copy_number_test.cpp)
target_link_libraries(
    geomodel_copy_number_test
    PRIVATE
        SHiP::GeometryServiceG4
        SHiP::GeometryServiceGeoModel
        GeoModelIO::GeoModelDBManager
        GeoModelIO::GeoModelWrite
        ${Geant4_LIBRARIES}
)
target_include_directories(
    geomodel_copy_number_test
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
)
add_test(NAME geomodel_copy_numbers COMMAND geomodel_copy_number_test)

# check_id_depths() on Geant4 replicas, which a GeoModel conversion may or
# may not produce: copies of a replica above or below the id level read the
# same id, and a replica at the id level is left unchecked.
add_executable(geometry_node_id_test tests/geometry_node_id_test.cpp)
target_link_libraries(geometry_node_id_test PRIVATE ${Geant4_LIBRARIES})
target_include_directories(
    geometry_node_id_test
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
)
add_test(NAME geometry_node_ids COMMAND geometry_node_id_test)

# Record mode: parsing the generators' `record` option, and value_or_throw,
# which turns a std::expected error into an exception.
add_executable(record_mode_test tests/record_mode_test.cpp)
target_include_directories(
    record_mode_test
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
)
add_test(NAME record_mode COMMAND record_mode_test)

# Dimuon boosts: the products of a boosted meson's decay get the inverse of
# the scale of its channel, on a hand-made Pythia record, and the boosted
# branching ratios times those weights give the original ones back.
add_executable(dimuon_boost_test tests/dimuon_boost_test.cpp)
target_link_libraries(
    dimuon_boost_test
    PRIVATE Pythia8::Pythia8 SHiP::DataModel SHiP::Units
)
target_include_directories(
    dimuon_boost_test
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
)
add_test(NAME dimuon_boost COMMAND dimuon_boost_test)
