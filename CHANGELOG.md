# Changelog

All notable changes to this project will be documented in this file.


## Unreleased
### Features

- Add support to TTree and TNtuple sources in count entries

## [0.6.0] - 2026-11-27

### Features

- Add detector labels
- Let sensitive_volumes entries name their detector
- Load field maps from a placement manifest
- *(geant4)* [**breaking**] Default to FairShip's physics configuration
- Add EnergyCutStackingAction
- *(geant4)* Fill geometry_node_id from copy numbers at a per-volume id_depth

### Bug fixes

- Map calorimeter patterns by name, not by truthiness
- Give the toy scoring volumes a test-fixture detector id
- *(geant4)* Record primaries below the energy cut
- *(bench)* Run bench-fixed-target under bash
- *(bench)* Tag fixed-target results from a modified tree as dirty
- Use ROOT::RFile with ROOT 6.42

### Refactor

- Resolve sensitive-volume detector ids at configuration time
- *(generators)* Register the event generators as explicit providers

### Documentation

- Describe sensitive_volumes and its detector ids
- Add a tutorial workflow for a single-momentum muon beam
- Record the fixed-target comparison with FairShip
- *(bench)* Name the measured SHAs for the fixed-target comparison

### Testing

- Cover sensitive-volume detector ids

### Miscellaneous

- Build and test on linux-aarch64
- Measure test coverage and upload it to Codecov
- Limit gcovr's search to the coverage build
- Open automated PRs as ship's mate
- Sync shared configs
- Update pixi lock file
- Fail pull requests on new clang-tidy findings

### Build

- Lock field-service 0.5.0 and ship-field-maps 0.1.0
- Move to field-service 0.6
- Require LLVM 20 for the clang-tidy-diff task
- Lock ROOT 6.42
## [0.5.0] - 2026-10-20

### Features

- Add configurable scoring planes to the geant4 module
- Place scoring planes in a Geant4 parallel world
- Require an explicit id for every scoring plane
- Add fixed-target production workflow with exit-absorber plane
- Keep only hit tracks and their ancestry
- *(file_source)* Read any MCParticle field and keep the event's origin
- *(geant4)* Write a scoring plane's particles for replay
- *(file_source)* [**breaking**] Drop the sim_particles replay mode
- *(geant4)* Replay plane particles from where they crossed the plane

### Bug fixes

- *(pixi)* Cap shipdatamodel below 0.6
- *(cmake)* Cap SHiPDataModel below 0.6
- Keep scoring-plane hits out of the detector-hit histograms
- Address the second scoring-plane review
- Give the exit-absorber plane FairShip's size
- Check scoring planes against the world's rotated bounds
- Widen the scoring-plane validation histograms
- Validate scoring planes when the parallel world is built
- Cover baryons up to |PDG| 5999 in h_plane_hit_pdg
- Write only the production plane's tracks and their ancestry
- Read output written with data-model 0.5
- *(geant4)* Leave out recorded tracks that descend from a recorded track
- *(geant4)* Replay recorded tracks that descend from a recorded track
- *(geant4)* Treat only status 201 as replay history

### Refactor

- Split scoring-plane validation and SD attachment
- Read scoring-plane sizes only for their shape
- Validate scoring planes in one place
- [**breaking**] Build against data-model 0.6, field_service 0.4 and geometry_service 0.5
- [**breaking**] Move aegir into the SHiP::aegir namespace

### Documentation

- *(pixi)* Note the geometry_service host dependency for dev builds
- Describe keep_particles and the fixed-target production workflow
- State that replayed particles restart from their origin

### Performance

- Count after_volume placements over the logical-volume graph

### Styling

- Declare the RNTuple anchor const in file_source

### Testing

- Predict the killing plane's record from the energy at plane 1
- Drop the misspelt key from the missing_name case

### Miscellaneous

- Add advisory builds against ShipSoft library mains

### Build

- Resolve SHiP packages from ship-experiment/stable
- Move to ship-random 0.4
- Cap the SHiP dependency pins at the next minor
- Move to geometry_service 0.6
## [0.4.0] - 2026-10-13

### Features

- *(output)* Publish EventHeader from every generator source (#94)
- *(units)* Add a quantity overload of magnitude
- *(sources)* Propagate EventHeader from genie_reader and file sources
- [**breaking**] Load field maps in the SHiP field-map format
- [**breaking**] Require phlex 0.4.1
- *(cmake)* Install the generator-source helper for external plugins
- *(geant4)* Track only final-state primaries
- Write each event's phlex event number
- *(generators)* Add a full-record output mode
- *(generators)* Record every mother, not just the first

### Bug fixes

- Build the SHiP siblings from source in the dev environment
- Let a failed git diff fail the clang-tidy-diff task
- Reject non-finite translations and place gun_st_field's maps
- Key Pythia's random numbers to the event number

### Refactor

- *(io)* Finish the TFile-to-RFile migration
- *(units)* Replace comment fences with typed acquisition
- *(workflows)* Take the stage name from lib in the file workflows
- Take PhiloxRng from ship-random

### Documentation

- Adopt AI policy
- Describe what the clang-tidy gate actually does, and fix the local check
- Say what a mismatched phlex --stage does to product labels
- *(genie)* Describe both mother branches

### Styling

- Satisfy ruff 0.16 default lint in scripts
- Apply the clang-tidy fixes that can be applied automatically

### Testing

- Check muon deflection in a generated field map
- Check that generator sources require their own stage key
- *(generator_status)* Match skip warnings to events by event number

### Miscellaneous

- Update pixi lock file
- Remove redundant PR checklist template
- Grant config-sync job explicit permissions
- Sync shared configs
- Update pixi lock file
- Gate merges on uniform aggregator checks
- Check C++ against the Core Guidelines with clang-tidy
- Update pixi lock file
- Update pixi lock file

### Build

- Require field-service 0.2.0
- Require Pythia 8.312
## [0.3.0] - 2026-07-25

### Features

- *(doxygen)* Add API documentation via Doxygen and GitHub Pages
- Migrate to Phlex 0.3.0 provider/selector API
- Rework event generators as Phlex sources
- *(lint)* Enforce conventional commits with commitizen
- Document opt-in multi-package dev environment
- Add file_source to read events from a ROOT RNTuple
- Add GENIE rootracker reader source
- Add FairShip cbmsim to flux ntuple converter
- Validate --selection in the flux converter
- Support counter sub-streams in PhiloxRng
- *(geant4)* Add optional GDML export of the constructed geometry
- *(geant4)* Default worker concurrency to framework parallelism
- Share the Geant4 geometry and its creator thread with other plugins
- Route all Geant4 unit conversions through a CLHEP bridge
- Type the Pythia8 boundary with canonical quantities
- *(geant4)* Log simulation progress every N events
- Type the GENIE and particle-gun boundaries
- *(lint)* Fence unit conventions with prek hooks
- Add user seed in fixed target generator
- *(geant4)* Seed the RNG per event from the data-cell index
- *(geant4)* Draw a random seed when none is configured
- *(workflows)* Expose the Geant4 seed as a jsonnet argument
- *(sources)* Add an optional seed to the generator sources
- *(workflows)* Pin source seeds where output is compared

### Bug fixes

- *(deps)* Add eigen as explicit dependency
- *(env)* Export GXSHAREDIR so gmex finds vis-attribute JSONs
- Use std::jthread for generator/master threads
- Correct and share the Philox counter-based RNG
- Widen PDG validation histogram to cover baryons
- Unroll install-hooks loop so deno_task_shell can parse it
- Publish provider products as interface types
- Error on Pythia8MTSource exhaustion
- *(geant4)* Report primaries skipped in build_primaries
- *(file_source)* Reject a negative skip in the constructor
- Guard non-positive POT, drop dead TFile.Open zombie checks
- Retry Pythia8 generation, fail hard after repeated errors
- Work around TGeo GDML import of colliding element names
- *(gdml)* Harden GDML tooling parsing and export checks
- Include averaged-A nuclides in the target list
- Clean geometry stores on the master thread at shutdown
- *(geant4)* Validate export_gdml path before the run manager
- Create production-cut G4Regions on the geometry thread
- Error on production-cut region pattern matching no volumes
- *(bench)* Pin single-threaded recipes to -j 1
- *(workflows)* Match production-cut regions to GeoModel volume names
- *(geant4)* Make a failed master init sticky instead of retrying
- *(geant4)* Clean geometry stores whenever the run manager exists
- *(lint)* Align unit fences with the documented policy
- *(geant4)* Fail cleanly on unknown physics lists, count worker kernels
- *(output)* Bound RNTuple writer memory in event and thread count
- *(output)* Scale the fill-context pool down to the thread count
- *(output)* Block on the fill-context pool to bound events in flight
- *(geant4)* Accept the full uint32 seed range, narrow determinism claim
- *(sources)* Reject invalid pythia_seed headroom

### Refactor

- Share Pythia helpers; guard null data, remap motherId
- Share provider registration and vector magnitude
- Publish constant providers on the job layer
- *(workflows)* Share config blocks via lib.libsonnet
- *(workflows)* Share WorldField field via lib.libsonnet
- Identify failing sub-generator in retry errors
- *(geant4)* Resolve the seed via the shared helper

### Documentation

- Link Doxygen API reference from README
- Propose event-level neutrino flux ntuple schema
- Record 2018 production sample POT table
- *(geant4)* Note that store-cleanup order is immaterial
- Document prek hooks in CONTRIBUTING
- Drop jemalloc from the benchmark comparison
- Record reserve-fix A/B and overhead attribution
- Extend the reproducibility notes to the generator sources

### Performance

- Bind RNTuple inputs directly; RAII for G4Event
- Read only the needed cbmsim branches in the flux converter
- Free GeoModel tree after conversion to reclaim memory
- *(geant4)* Retain hit-buffer capacity across events
- *(geant4)* Use initial-exec TLS for the plugin

### Styling

- Clang-format
- Allow C++17 headers in cpplint, use std::filesystem

### Testing

- Add determinism check; ignore profiling artifacts
- Cover seeded reproduction and the unseeded random draw

### Miscellaneous

- Update pixi lock file
- Update pixi lock file
- Lint with prek via pixi
- Enable Renovate via shared preset
- Update pixi lock file
- Update pull request template
- Add release workflow and shared-config sync
- Add physics smoke test with metrics tracking
- *(bench)* Add performance measurement protocol

### Build

- Collapse plugin boilerplate into aegir_add_plugin()
- Depend on field-service sub-packages, refresh to build 1
- Fail configure on unusable pythia8-config output
- Require the released shipgeometryservice >=0.3
- Refresh pixi.lock for shipgeometryservice 0.3.0
- Require shipdatamodel >=0.2 for the SHiPUnits target
- *(geant4)* Gate initial-exec TLS behind an option
## [0.2.0] - 2026-06-18

### Features

- Resolve geometry DB path via SHIPGEOMETRY_ROOT
- *(ci)* Add pixi-based build and CI workflow
- *(bench)* Geant4 tracing, flamegraph, and saturated sweep tooling
- *(field)* Integrate SHiPFieldService magnetic field service

### Bug fixes

- *(workflows)* Use bare db_file name in remaining geomodel workflows
- Improve SHIPGEOMETRY_ROOT path resolution
- *(deps)* Use libjsonnet instead of broken jsonnet CLI package
- *(trace)* Emit kernel TIDs and thread-name metadata
- *(field)* Error on unmatched volume_pattern; drop unused field decl
- *(deps)* Pin root_cxx_standard==23 to match aegir's C++ standard

### Refactor

- *(sim_output)* Switch validation I/O to ROOT 7 RFile + RHist
- *(workflows)* Parameterise gun_st_geomodel event count via extVar

### Documentation

- *(readme)* Expand pixi usage guide
- Contributing — point at pixi for the dev environment

### Styling

- Pre-commit fixes
- Pre-commit fixes

### Testing

- *(field)* Add smoke workflows exercising covfie + per-region wiring

### Miscellaneous

- Add LICENSE.md symlink for GitHub detection
- Use copy instead of symlink for LICENSE.md
- *(docs)* Fix link to phlex in readme
- Use ShipSoft/.github reusable workflows
- Update pixi lock file
- Add project information to CMake
## [0.1.0] - 2026-05-06
