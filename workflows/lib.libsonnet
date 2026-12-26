// lib.libsonnet — building blocks shared by the aegir workflows.
//
// Workflows compose these with jsonnet object merging, e.g.
//   lib.geant4 { concurrency: 4 }
// overrides or extends a block without repeating it.
{
  // Phlex requires every job to name its stage; products are labelled with
  // it. Workflows set `stage: lib.stage` at the top level, and `phlex
  // --stage` overrides it.
  stage:: 'simulation',

  // A file path with empty and `.` components dropped, so that `./a.root`,
  // `a.root` and `.//a.root` compare equal. Jsonnet cannot see the filesystem:
  // `..`, symlinks and an absolute path against a relative one are not
  // resolved.
  normal_path(path)::
    (if std.startsWith(path, '/') then '/' else '')
    + std.join('/', [c for c in std.split(path, '/') if c != '' && c != '.']),

  // True if no two of `paths` name the same file as far as normal_path can
  // tell. Workflows assert it on their input and output files, since the
  // writers recreate their files and would overwrite an input.
  distinct_files(paths)::
    local normal = [$.normal_path(p) for p in paths];
    std.length(std.set(normal)) == std.length(normal),

  driver(events):: {
    cpp: 'generate_layers',
    layers: {
      event: { total: events },
    },
  },

  // Reading events from an RNTuple written by an earlier job: the driver and
  // the source block, both from the same file and skip. The driver counts the
  // file's entries, so the job runs from entry `skip` to the end of the file,
  // or `events` events if that is fewer.
  //   local input = lib.file_input('in.root', 'plane_particles');
  //   { driver: input.driver, sources: { input: input.source } }
  file_input(infile, product='mc_particles', skip=0, events=null, ntuple='events'):: {
    driver:: {
      cpp: 'rntuple_entries',
      input_file: infile,
      ntuple: ntuple,
      skip: skip,
      [if events != null then 'events']: events,
    },
    source:: {
      cpp: 'file_source',
      input_file: infile,
      ntuple: ntuple,
      product: product,
      skip: skip,
    },
  },

  // ── resources ──────────────────────────────────────────────────────────
  // The field and the geometry go in a workflow's top-level `resources`
  // table. Phlex builds them once, before any module loads.
  null_field:: { cpp: 'field_null_provider' },

  // Field maps in the SHiP field-map format. Each magnet names a `file`
  // (bare names resolve via $SHIPFIELD_ROOT/share/field/), the `map` inside
  // it, and optionally a `translation` [x, y, z] in mm placing the map's
  // origin in the global frame.
  // Outside a map's grid there is no field, as in the reconstruction (Trout)
  // and FairShip. Add `{ outside_map: 'clamp' }` to keep the value at the
  // nearest node instead; a map whose border field is not zero then gets a
  // warning.
  field_map(magnets):: {
    cpp: 'field_map_provider',
    magnets: magnets,
  },

  // Magnets, maps and their placements from a placement manifest (field_service
  // docs/placements_format.md). The default is the SHiP muon shield and
  // spectrometer manifest that ship-field-maps installs under
  // $SHIPFIELD_ROOT/share/field/.
  field_placements(manifest='placements.json'):: {
    cpp: 'field_map_provider',
    placements: manifest,
  },

  // 0.5 T constant By over the whole World volume — the field-smoke setup.
  world_field_05T_y:: self.field_map([
    {
      name: 'WorldField',
      volume_pattern: 'World',
      file: 'world_05T_y.root',
      map: 'world_05T_y',
    },
  ]),

  builtin_geometry:: { cpp: 'geometry_builtin_provider' },

  geomodel_geometry:: {
    cpp: 'geometry_geomodel_provider',
    db_file: 'ship_geometry.db',
    // The detectors' active volumes, by their logical-volume names in
    // ShipSoft/geometry. Every entry names its detector because the bare
    // patterns (upstream_tagger, trackers, calorimeter, timing_detector) also
    // match the subsystems' containers, walls and absorbers.
    sensitive_volumes: [
      // The upstream-tagger tiles. A tile's own tag (id_depth 0) numbers it,
      // but only within its region: shipgeometry 0.3.0 restarts the count in
      // each of the tagger's seven regions (four of fine tiles, three of
      // coarse), and the level above numbers the regions. No id_depth tells
      // all the tiles apart, so aegir warns about both volumes, and a hit's
      // geometry_node_id is its tile's index in the region until the
      // geometry numbers the tiles across the tagger. Tracked in
      // ShipSoft/geometry#169 (the numbering), ShipSoft/aegir#169 (telling
      // placements of one volume apart) and ShipSoft/aegir#167 (a volume id
      // for every hit).
      { pattern: '/SHiP/upstream_tagger/fine_tile', detector: 'UpstreamTagger', id_depth: 0 },
      { pattern: '/SHiP/upstream_tagger/coarse_tile', detector: 'UpstreamTagger', id_depth: 0 },
      // The SBT's liquid-scintillator cells. Their aluminium walls share the
      // prefix, so this matches them too (ShipSoft/geometry#173). Neither
      // carries a tag (ShipSoft/geometry#169), so their hits get
      // geometry_node_id -1. Each cell is a logical volume of its own, placed
      // once, but all of them give -1, so aegir warns once for the detector.
      { pattern: '/SHiP/decay_volume/sbt/sensors', detector: 'SurroundTagger' },
      // The straw gas, not the straw_wall around it. Every straw's gas has
      // the same tag; the straw's id is on its wall, one level up.
      { pattern: '/SHiP/trackers/straw_gas', detector: 'StrawTubes', id_depth: 1 },
      // The HPL fibre cores (not their cladding) and the scintillator bars.
      // Neither they nor any level above them carries a tag that tells them
      // apart, so their hits get geometry_node_id -1, and aegir warns about
      // each of their 72 logical volumes (48 fibre-core, 12 wide_pvt, 12
      // thin_ps). The calorimeter digitisation finds a hit's channel from
      // its position instead. Until the geometry tags them, strict_node_ids
      // stops any job that uses this list. Tracked in ShipSoft/geometry#169
      // (the tags), ShipSoft/aegir#169 (telling placements of one volume
      // apart) and ShipSoft/aegir#167 (the calorimeter's volume ids).
      { pattern: 'HPL_FiberCoreLog', detector: 'Calorimeter' },
      { pattern: '/SHiP/calorimeter/wide_pvt', detector: 'Calorimeter' },
      { pattern: '/SHiP/calorimeter/thin_ps', detector: 'Calorimeter' },
      // The bars, not the air-filled /SHiP/timing_detector container.
      { pattern: '/SHiP/timing_detector/bar', detector: 'TimingDetector' },
    ],
  },

  // ── sources ────────────────────────────────────────────────────────────
  // The generator sources follow the same seeding convention as the geant4
  // module below: without a `seed`, each run draws a random one (logged at
  // startup, so a run can be reproduced after the fact). Merge one in for
  // reproducible primaries, e.g. lib.gun { seed: 12345 }.
  // Default spray gun: 10–100 GeV μ− in a narrow cone from z = −500 mm.
  gun:: {
    cpp: 'particle_gun_source',
    pdg: 13,
    p_min: 10.0,  // GeV/c
    p_max: 100.0,  // GeV/c
    max_theta: 0.1,  // rad
    vertex_z: -500.0,  // mm
  },

  // Pencil beam for the field smokes: straight 20 GeV μ− from z = −2 m.
  pencil_gun:: {
    cpp: 'particle_gun_source',
    pdg: 13,
    p_min: 20.0,  // GeV/c
    p_max: 20.0,  // GeV/c
    max_theta: 0.0,  // rad
    vertex_z: -2000.0,  // mm
  },

  // `record` selects how much of the generator's event record is emitted:
  // 'final_state' (only what Geant4 will track) or 'full' (the whole record,
  // with HepMC statuses and mother links intact — several times larger; the
  // geant4 module still tracks only status-1 entries). See
  // docs/generator_record.md.
  pythia8:: {
    cpp: 'pythia8_source',
    beam_energy: 400.0,  // GeV
    process: 'SoftQCD:inelastic',
    record: 'final_state',
  },

  fixed_target:: {
    cpp: 'fixed_target_source',
    beam_energy: 400.0,  // GeV
    target_z: 74,  // proton number, not a coordinate
    target_a: 184,
    // Target z extents to be determined from GeoModel geometry
    target_z_start: 0.0,  // mm
    target_z_end: 1164.0,  // mm
    interaction_length: 191.9,  // mm
    tau0_threshold: 1.0,  // mm/c
    record: 'final_state',
    // The boost applies only to the mesons Pythia decays, not to those
    // produced in Geant4. The products of a boosted decay are weighted back
    // (MCParticle::weight): 1/factor for a mu+ mu- channel, and the inverse of
    // the other channels' scale for any other.
    dimuon_br_factor: 1.0,  // boost in branching fractions of light resonances to dimuons
  },

  // Neutrino interactions pre-generated with GENIE, read from a rootracker
  // file (gntpc -f rootracker); see docs/genie.md for how to produce one.
  genie_reader:: {
    cpp: 'genie_reader_source',
    file: 'genie_events.rootracker.root',
    record: 'final_state',
  },

  // LLP decays pre-generated with EventCalc-SHiP, read from a .dat record.
  // Rows carry a per-event decay probability, published as the event weight;
  // see docs/eventcalc.md.
  eventcalc:: {
    cpp: 'eventcalc_source',
    file: 'eventcalc_events.dat',
  },

  // The same pairing as file_input for the other file-reading sources: the
  // driver counts the file's events, so the job runs from entry `skip` to the
  // end of the file, or `events` events if that is fewer.
  //   local input = lib.genie_input('events.rootracker.root');
  //   { driver: input.driver, sources: { genie_reader: input.source } }
  genie_input(file, skip=0, events=null, tree='gRooTracker'):: {
    driver:: {
      cpp: 'ttree_entries',
      file: file,
      tree: tree,
      skip: skip,
      [if events != null then 'events']: events,
    },
    source:: $.genie_reader { file: file, tree: tree, first_entry: skip },
  },

  eventcalc_input(file, skip=0, events=null):: {
    driver:: {
      cpp: 'eventcalc_entries',
      file: file,
      skip: skip,
      [if events != null then 'events']: events,
    },
    source:: $.eventcalc { file: file, first_entry: skip },
  },

  // ── modules ────────────────────────────────────────────────────────────
  // Without a `seed`, each run draws a random one (logged at startup, so a
  // run can be reproduced after the fact). Merge one in for reproducible
  // output, e.g. lib.geant4 { seed: 12345 }.
  geant4:: {
    cpp: 'geant4_module',
    verbosity: 0,
  },

  // Crossing-mode Geant4 for the GeoModel workflows: scoring-plane SD with a
  // KE threshold, production-cut regions in the target/absorber, tracked-
  // particle KE cut. Seeding works as for `geant4` above.
  geant4_crossing:: {
    cpp: 'geant4_module',
    sd_mode: 'crossing',
    ke_threshold: 0.5,  // GeV
    energy_cut: true,
    particle_ke_cut: 1.0,  // GeV
    regions: { '/SHiP/target': 50, '/SHiP/muon_shield/magn_absorb': 50 },  // production cuts [mm]
  },

  // FairShip's exitHadronAbsorber scoring plane for the GeoModel geometry, as
  // an entry for the geant4 module's `scoring_planes`: 1 cm behind the
  // hadron absorber, in the air gap before the first muon-shield
  // magnet (absorber end at z = 4350 mm, magn_1 from 4550 mm), with
  // FairShip's size (3.56 m - 1 mm by 1.7 m - 1 mm half-widths, 1 mm
  // half-thickness). That is wider than the muon-shield container
  // (±1810 mm in x), which a scoring plane may be: it lives in its own
  // parallel world, so it also records what passes beside the shield.
  // It records every track reaching it — muons, neutrinos and all others —
  // and stops it, so nothing is tracked beyond. The tracks it records going
  // downstream are also written as plane_particles, as they entered the
  // plane and with their ancestry, for workflows/plane_replay.jsonnet to
  // simulate further. Merge in a `ke_threshold` (GeV) to match the run's energy cut.
  exit_hadron_absorber_plane:: {
    name: 'exit_hadron_absorber',
    id: 1,
    half_x: 3559.0,  // mm
    half_y: 1699.0,  // mm
    half_z: 1.0,  // mm
    after_volume: '/SHiP/muon_shield/magn_absorb',
    gap: 10.0,  // mm
    kill: true,
    record_particles: true,
  },

  noop_output:: { cpp: 'sim_output_module', mode: 'noop' },

  // The writing modes also accept two optional keys bounding the writer's
  // memory use (issue #77): cluster_size_mib (default 32) and fill_contexts
  // (default 4, or the phlex thread count if lower). Override by merging, e.g.
  //   lib.full_output(f, h) { cluster_size_mib: 16, fill_contexts: 8 }
  //
  // Pass `events`, the same total given to lib.driver, so the provenance record
  // records how many events were requested and readers can tell a complete
  // file from one whose job stopped early. Without it the record stores null.
  // Jobs driven by file_input, genie_input or eventcalc_input leave it null:
  // their driver decides the total from the input file, and passing their
  // `events` cap would make a short last chunk look like a job that stopped
  // early. For them, the input's entry count is the reference.
  //
  // Both writers recreate their file, so the two paths must differ.
  mc_only_output(rntuple_file, histo_file, events=null):: {
    assert $.distinct_files([rntuple_file, histo_file]) : 'the RNTuple and histogram files must differ, one would overwrite the other',
    cpp: 'sim_output_module',
    mode: 'mc_only',
    rntuple_file: rntuple_file,
    histo_file: histo_file,
    [if events != null then 'n_events_requested']: events,
  },

  full_output(rntuple_file, histo_file, events=null):: {
    assert $.distinct_files([rntuple_file, histo_file]) : 'the RNTuple and histogram files must differ, one would overwrite the other',
    cpp: 'sim_output_module',
    mode: 'full',
    rntuple_file: rntuple_file,
    histo_file: histo_file,
    [if events != null then 'n_events_requested']: events,
  },

  // The job's event total, given once: the driver and the output's
  // provenance n_events_requested both come from it, so they cannot drift.
  //   local job = lib.events(N);
  //   { driver: job.driver, modules: { output: job.full_output(f, h) } }
  events(n):: {
    driver:: $.driver(n),
    full_output(rntuple_file, histo_file):: $.full_output(rntuple_file, histo_file, n),
    mc_only_output(rntuple_file, histo_file):: $.mc_only_output(rntuple_file, histo_file, n),
  },

  // The workflow with its whole configuration recorded in the output's
  // provenance (the `config` of its "provenance" record, as JSON), together
  // with the seeds it sets. `output` names the sim_output_module. Seeds a module
  // draws at random because none is configured are not recorded.
  //   lib.with_run_info({ driver: ..., sources: ..., modules: { output: ... } })
  // run_info is built from `self`, the workflow as finally composed, so a
  // caller that extends the result (`lib.with_run_info({...}) { ... }`) records
  // its overrides too. run_info itself is hidden while serialising.
  with_run_info(workflow, output='output')::
    workflow + {
      local job = self,
      modules+: {
        [output]+: {
          run_info: std.manifestJsonMinified(
            job { modules+: { [output]+: { run_info:: null } } }
          ),
        },
      },
    },
}
