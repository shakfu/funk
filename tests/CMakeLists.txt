# The test suite, one ctest test per check; tests/check.sh runs each and
# documents what they check. `make test` runs them in parallel; one by
# name: ctest --test-dir build -R gcdeep. Labels: run, example, game, error,
# repl, ffi, stress, cli, lib, hosts, embed, kernels.

set(CHECK sh ${PROJECT_SOURCE_DIR}/tests/check.sh)

# funk_test(NAME LABELS ARGS...)
function(funk_test name labels)
  add_test(NAME ${name} COMMAND ${CHECK} ${ARGN})
  set_tests_properties(${name} PROPERTIES ENVIRONMENT "FUNK=$<TARGET_FILE:funk>" LABELS "${labels}" TIMEOUT 300)
endfunction()

# counts allocation, freeing and locking on an armed thread, when inserted (kernels/noalloc)
if(NOT WIN32)
  add_library(noalloc SHARED noalloc.c)
  target_link_libraries(noalloc PRIVATE ${CMAKE_DL_LIBS})
endif()

file(GLOB runs RELATIVE ${PROJECT_SOURCE_DIR} CONFIGURE_DEPENDS
     ${PROJECT_SOURCE_DIR}/tests/run/*.fk ${PROJECT_SOURCE_DIR}/examples/*.fk)
foreach(f ${runs})
  get_filename_component(n ${f} NAME_WE)
  get_filename_component(d ${f} DIRECTORY)
  set(label run)
  if(d STREQUAL "examples")
    set(label example)
  endif()
  foreach(mode interp compiled plain types wall)
    funk_test(${label}/${n}/${mode} ${label} run ${f} ${mode})
  endforeach()
  foreach(mode reuse fuse report)
    if(EXISTS ${PROJECT_SOURCE_DIR}/${d}/${n}.${mode})
      funk_test(${label}/${n}/${mode} ${label} run ${f} ${mode})
    endif()
  endforeach()
endforeach()

# modules in lib/, imported through -M lib
file(GLOB libs RELATIVE ${PROJECT_SOURCE_DIR} CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/tests/lib/*.fk)
foreach(f ${libs})
  get_filename_component(n ${f} NAME_WE)
  foreach(mode interp compiled plain types wall)
    funk_test(lib/${n}/${mode} lib run ${f} ${mode} -M lib)
  endforeach()
endforeach()

# graph.fk's imports are given to funk by both hosts, which Linux needs (tests/graph_imports.sh)
add_test(NAME lib/graph_imports COMMAND sh ${PROJECT_SOURCE_DIR}/tests/graph_imports.sh WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(lib/graph_imports PROPERTIES LABELS lib)

# reload during playback, through funk_call (bench/reload.c); fails on a misplaced onset
add_test(NAME lib/reload COMMAND reload ${PROJECT_SOURCE_DIR}/lib 4000)
set_tests_properties(lib/reload PROPERTIES LABELS lib TIMEOUT 300)

# funk-live on a virtual clock, printing its messages (projects/funk-live)
add_test(NAME hosts/midi
  COMMAND sh -c "\"$<TARGET_FILE:funk-live>\" --no-sleep --cycle 2000 --script tests/hosts/midi.txt 2>&1 | diff tests/hosts/midi.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(hosts/midi PROPERTIES LABELS hosts TIMEOUT 300)
# ... with --dirt: SuperDirt's bundles, decoded (tests/hosts/dirt.txt)
add_test(NAME hosts/dirt
  COMMAND sh -c "\"$<TARGET_FILE:funk-live>\" --no-sleep --cycle 2000 --dirt 57120 --script tests/hosts/dirt.txt 2>&1 | diff tests/hosts/dirt.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(hosts/dirt PROPERTIES LABELS hosts TIMEOUT 300)
# ... a file that imports dsp, without --audio (tests/hosts/dirt-dsp.fk)
add_test(NAME hosts/dirt-dsp
  COMMAND sh -c "\"$<TARGET_FILE:funk-live>\" tests/hosts/dirt-dsp.fk --no-sleep --cycle 2000 --dirt 57120 --script tests/hosts/dirt-dsp.txt 2>&1 | diff tests/hosts/dirt-dsp.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(hosts/dirt-dsp PROPERTIES LABELS hosts TIMEOUT 300)
# ... Tidal's slots, d1 and p "name" (lib/stream.fk), to SuperDirt and to MIDI
add_test(NAME hosts/slots
  COMMAND sh -c "\"$<TARGET_FILE:funk-live>\" --no-sleep --cycle 2000 --dirt 57120 --script tests/hosts/slots.txt 2>&1 | diff tests/hosts/slots.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(hosts/slots PROPERTIES LABELS hosts TIMEOUT 300)
add_test(NAME hosts/slots-midi
  COMMAND sh -c "\"$<TARGET_FILE:funk-live>\" --no-sleep --cycle 2000 --script tests/hosts/slots_midi.txt 2>&1 | diff tests/hosts/slots_midi.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(hosts/slots-midi PROPERTIES LABELS hosts TIMEOUT 300)
add_test(NAME hosts/commands
  COMMAND sh -c "\"$<TARGET_FILE:funk-live>\" --no-sleep --cycle 2000 --dirt 57120 --script tests/hosts/commands.txt 2>&1 | diff tests/hosts/commands.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(hosts/commands PROPERTIES LABELS hosts TIMEOUT 300)
# ... --watch: what each save plays, in real time
add_test(NAME hosts/watch COMMAND tests/hosts/watch.sh $<TARGET_FILE:funk-live> WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(hosts/watch PROPERTIES LABELS "hosts;realtime" TIMEOUT 300)
# ... inputs of several lines (projects/funk/cli/input.h)
add_test(NAME hosts/multiline
  COMMAND sh -c "\"$<TARGET_FILE:funk-live>\" --no-sleep --cycle 2000 --dirt 57120 --script tests/hosts/multiline.txt 2>&1 | diff tests/hosts/multiline.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(hosts/multiline PROPERTIES LABELS hosts TIMEOUT 300)
# ... typed at a terminal, in both programs
add_test(NAME hosts/typed COMMAND python3 tests/hosts/typed.py $<TARGET_FILE:funk> $<TARGET_FILE:funk-live> WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(hosts/typed PROPERTIES LABELS "hosts;repl;realtime" TIMEOUT 120)
add_test(NAME hosts/tempo
  COMMAND sh -c "\"$<TARGET_FILE:funk-live>\" --no-sleep --dirt 57120 --script tests/hosts/tempo.txt 2>&1 | diff tests/hosts/tempo.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(hosts/tempo PROPERTIES LABELS hosts TIMEOUT 300)
add_test(NAME hosts/state
  COMMAND sh -c "\"$<TARGET_FILE:funk-live>\" --no-sleep --cycle 2000 --dirt 57120 --script tests/hosts/state.txt 2>&1 | diff tests/hosts/state.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(hosts/state PROPERTIES LABELS hosts TIMEOUT 300)
add_test(NAME hosts/transitions
  COMMAND sh -c "\"$<TARGET_FILE:funk-live>\" --no-sleep --cycle 2000 --dirt 57120 --script tests/hosts/transitions.txt 2>&1 | diff tests/hosts/transitions.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(hosts/transitions PROPERTIES LABELS hosts TIMEOUT 300)
# ... both under FUNK_GCSTRESS, whose check of marks read an interpreter
# frame's unset slot as a root (docs/dev/261110-gcstress-chkstk.md)
add_test(NAME hosts/slots-gcstress
  COMMAND sh -c "\"$<TARGET_FILE:funk-live>\" --no-sleep --cycle 2000 --dirt 57120 --script tests/hosts/slots.txt 2>&1 | diff tests/hosts/slots.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
add_test(NAME hosts/slots-midi-gcstress
  COMMAND sh -c "\"$<TARGET_FILE:funk-live>\" --no-sleep --cycle 2000 --script tests/hosts/slots_midi.txt 2>&1 | diff tests/hosts/slots_midi.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(hosts/slots-gcstress hosts/slots-midi-gcstress PROPERTIES LABELS "hosts;stress" TIMEOUT 300 ENVIRONMENT FUNK_GCSTRESS=1)
# ... with --audio: a graph of lib/kernels.fk, rendered on the virtual clock
add_test(NAME hosts/audio
  COMMAND sh -c "\"$<TARGET_FILE:funk-live>\" --audio --no-sleep --cycle 2000 --script tests/hosts/audio.txt 2>&1 | diff tests/hosts/audio.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(hosts/audio PROPERTIES LABELS hosts TIMEOUT 300 ENVIRONMENT "XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/cache")
# ... pat's notes on voices of the graph
add_test(NAME hosts/voices
  COMMAND sh -c "\"$<TARGET_FILE:funk-live>\" --audio --voices 2 --no-sleep --cycle 2000 --script tests/hosts/voices.txt 2>&1 | diff tests/hosts/voices.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(hosts/voices PROPERTIES LABELS hosts TIMEOUT 300 ENVIRONMENT "XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/cache")
# ... control patterns as MIDI and on the voices (lib/control.fk)
add_test(NAME hosts/controls
  COMMAND sh -c "\"$<TARGET_FILE:funk-live>\" --audio --voices 2 --no-sleep --cycle 2000 --script tests/hosts/controls.txt 2>&1 | diff tests/hosts/controls.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(hosts/controls PROPERTIES LABELS hosts TIMEOUT 300 ENVIRONMENT "XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/cache")
# ... control patterns as events of dirt's templates (docs/dev/dirt-sound.md)
add_test(NAME hosts/events
  COMMAND sh -c "\"$<TARGET_FILE:funk-live>\" --audio --no-sleep --cycle 2000 --script tests/hosts/events.txt 2>&1 | diff tests/hosts/events.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(hosts/events PROPERTIES LABELS hosts TIMEOUT 300 ENVIRONMENT "XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/cache")
# ... slots with --audio alone
add_test(NAME hosts/defaults
  COMMAND sh -c "\"$<TARGET_FILE:funk-live>\" --audio --no-sleep --cycle 2000 --script tests/hosts/defaults.txt 2>&1 | diff tests/hosts/defaults.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(hosts/defaults PROPERTIES LABELS hosts TIMEOUT 300 ENVIRONMENT "XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/cache")
# ... d.kit's samples on m.kit's notes, by name, from tests/hosts/samples
add_test(NAME hosts/kit
  COMMAND sh -c "\"$<TARGET_FILE:funk-live>\" --audio --no-sleep --cycle 2000 --script tests/hosts/kit.txt 2>&1 | diff tests/hosts/kit.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(hosts/kit PROPERTIES LABELS hosts TIMEOUT 300 ENVIRONMENT "XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/cache")
# ... make demo's script: it evaluates without an error (examples/demo.txt)
add_test(NAME hosts/demo
  COMMAND sh -c "\"$<TARGET_FILE:funk-live>\" --audio --no-sleep --cycle 2000 --script examples/demo.txt 2>&1 | grep -v 'audio peak' | diff examples/demo.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(hosts/demo PROPERTIES LABELS hosts TIMEOUT 300 ENVIRONMENT "XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/cache")
# the CLAP plugin in a headless host: evaluation, clips, Stop, state, Live
# (projects/clap/test_clap_host.cpp; cases in tests/hosts/clap.txt)
if(TARGET funk_live_clap)
  add_test(NAME hosts/clap_units COMMAND test_clap_units)
  add_test(NAME hosts/clap COMMAND test_clap_host $<TARGET_FILE:funk_live_clap>
    ${CMAKE_CURRENT_SOURCE_DIR}/hosts/clap.txt 57291)
  set_tests_properties(hosts/clap_units PROPERTIES LABELS "hosts;clap")
  # serial: its real-time checks need the evaluator thread to run within the 50 ms
  # lookahead, which a loaded machine misses: under ctest -j 10, a note 3 ms late
  set_tests_properties(hosts/clap PROPERTIES LABELS "hosts;clap" TIMEOUT 120 RUN_SERIAL TRUE
    ENVIRONMENT "FUNK_LIVE_CLAP_UDP_PORT=57291;XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/cache")
  # saved state does not turn UDP on without FUNK_LIVE_CLAP_UDP_PORT; the control instance
  # binds 29170, below macOS's and Linux's ephemeral ranges, so no client socket takes it
  add_test(NAME hosts/clap/state-udp COMMAND test_clap_host $<TARGET_FILE:funk_live_clap> --state-udp 29170 FUNK_LIVE_CLAP_UDP_PORT)
  set_tests_properties(hosts/clap/state-udp PROPERTIES LABELS "hosts;clap" TIMEOUT 60 SKIP_RETURN_CODE 77
    ENVIRONMENT "XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/cache")
  # ... with tests/noalloc.c inserted, which counts allocation and locking in process()
  if(TARGET noalloc)
    if(APPLE)
      set(INSERT DYLD_INSERT_LIBRARIES)
    else()
      set(INSERT LD_PRELOAD)
    endif()
    add_test(NAME hosts/clap/noalloc COMMAND test_clap_host $<TARGET_FILE:funk_live_clap>
      ${CMAKE_CURRENT_SOURCE_DIR}/hosts/clap.txt 57293)
    set_tests_properties(hosts/clap/noalloc PROPERTIES LABELS "hosts;clap" TIMEOUT 120 RUN_SERIAL TRUE
      ENVIRONMENT "FUNK_LIVE_CLAP_UDP_PORT=57293;XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/cache;${INSERT}=$<TARGET_FILE:noalloc>")
  endif()
  # simulator mode: a script's steps in turn, logged (projects/clap/simulator.hpp)
  set(SIM_LOG ${CMAKE_CURRENT_BINARY_DIR}/sim.log)
  add_test(NAME hosts/clap/sim COMMAND test_clap_host $<TARGET_FILE:funk_live_clap> --sim ${SIM_LOG})
  set_tests_properties(hosts/clap/sim PROPERTIES LABELS "hosts;clap" TIMEOUT 60 RUN_SERIAL TRUE
    ENVIRONMENT "FUNK_LIVE_CLAP_SIM=${CMAKE_CURRENT_SOURCE_DIR}/hosts/sim.fk;FUNK_LIVE_CLAP_SIM_LOG=${SIM_LOG};FUNK_LIVE_CLAP_SIM_INTERVAL=0.5;XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/cache")
  if(TARGET noalloc)
    add_test(NAME hosts/clap/sim/noalloc COMMAND test_clap_host $<TARGET_FILE:funk_live_clap> --sim ${SIM_LOG}.noalloc)
    set_tests_properties(hosts/clap/sim/noalloc PROPERTIES LABELS "hosts;clap" TIMEOUT 60 RUN_SERIAL TRUE
      ENVIRONMENT "FUNK_LIVE_CLAP_SIM=${CMAKE_CURRENT_SOURCE_DIR}/hosts/sim.fk;FUNK_LIVE_CLAP_SIM_LOG=${SIM_LOG}.noalloc;FUNK_LIVE_CLAP_SIM_INTERVAL=0.5;XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/cache;${INSERT}=$<TARGET_FILE:noalloc>")
  endif()
  # a dense dirt set, headless (docs/dev/dirt-acceptance.md, step 5): no block over budget,
  # labelled realtime, not clap, as CI's shared machines miss it; and no allocation
  set(SIM_DIRT_ENV "FUNK_LIVE_CLAP_SIM=${CMAKE_CURRENT_SOURCE_DIR}/hosts/sim-dirt.fk;FUNK_LIVE_CLAP_SIM_INTERVAL=3;XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/cache")
  add_test(NAME hosts/clap/sim-dirt COMMAND test_clap_host $<TARGET_FILE:funk_live_clap> --sim-dirt ${SIM_LOG}.dirt 20 budget
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
  set_tests_properties(hosts/clap/sim-dirt PROPERTIES LABELS "hosts;realtime" TIMEOUT 60 RUN_SERIAL TRUE
    ENVIRONMENT "${SIM_DIRT_ENV};FUNK_LIVE_CLAP_SIM_LOG=${SIM_LOG}.dirt")
  if(TARGET noalloc)
    add_test(NAME hosts/clap/sim-dirt/noalloc COMMAND test_clap_host $<TARGET_FILE:funk_live_clap> --sim-dirt ${SIM_LOG}.dirt.noalloc 20 any
      WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
    set_tests_properties(hosts/clap/sim-dirt/noalloc PROPERTIES LABELS "hosts;clap" TIMEOUT 60 RUN_SERIAL TRUE
      ENVIRONMENT "${SIM_DIRT_ENV};FUNK_LIVE_CLAP_SIM_LOG=${SIM_LOG}.dirt.noalloc;${INSERT}=$<TARGET_FILE:noalloc>")
  endif()
  # the editor's syntax colours: drawn where ImGui draws its text, headless
  add_test(NAME hosts/clap/colours COMMAND test_editor_colours)
  set_tests_properties(hosts/clap/colours PROPERTIES LABELS "hosts;clap")
  # the editor's syntax colours, where projects/tree-sitter-funk's parser is generated
  if(TARGET test_funk_highlight)
    add_test(NAME hosts/clap/highlight COMMAND test_funk_highlight)
    set_tests_properties(hosts/clap/highlight PROPERTIES LABELS "hosts;clap")
  endif()
  # graph.fk's glue is linked in: with no C compiler, audio still plays and no glue is compiled
  set(CACHE_DIR ${CMAKE_CURRENT_BINARY_DIR}/clap-cache)
  # the host's output is shown only if it fails
  add_test(NAME hosts/clap/nocc COMMAND sh -c "rm -rf \"$0\" && { \"$1\" \"$2\" \"$3\" 57292 >\"$0.log\" 2>&1 || { cat \"$0.log\"; exit 1; }; } && ls \"$0\"/funk/ffi 2>/dev/null | wc -l"
    ${CACHE_DIR} $<TARGET_FILE:test_clap_host> $<TARGET_FILE:funk_live_clap> ${CMAKE_CURRENT_SOURCE_DIR}/hosts/clap.txt)
  set_tests_properties(hosts/clap/nocc PROPERTIES LABELS "hosts;clap" TIMEOUT 240 RUN_SERIAL TRUE
    ENVIRONMENT "FUNK_LIVE_CLAP_UDP_PORT=57292;CC=/nonexistent/cc;XDG_CACHE_HOME=${CACHE_DIR}" PASS_REGULAR_EXPRESSION "^ *0\n$")
endif()

# libfunk.h from a host's C (docs/dev/embedding.md)
# funk_glue: an import's glue linked in, so no C compiler is run; without it, $CC is
set(LINKED_GLUE ${CMAKE_CURRENT_BINARY_DIR}/embed_glue.c)
add_custom_command(OUTPUT ${LINKED_GLUE}
  COMMAND funk_tool emit-c --glue ${CMAKE_CURRENT_SOURCE_DIR}/embed/linked.fk -o ${LINKED_GLUE}
  DEPENDS funk_tool ${CMAKE_CURRENT_SOURCE_DIR}/embed/linked.fk)
add_executable(embed_glue embed/glue.c ${LINKED_GLUE})
target_include_directories(embed_glue PRIVATE embed)
target_link_libraries(embed_glue PRIVATE libfunk)
add_test(NAME embed/glue COMMAND embed_glue ${CMAKE_CURRENT_SOURCE_DIR}/embed)
add_test(NAME embed/glue/none COMMAND embed_glue ${CMAKE_CURRENT_SOURCE_DIR}/embed --no-glue)
set_tests_properties(embed/glue PROPERTIES LABELS "embed;ffi" PASS_REGULAR_EXPRESSION "^42\n$"
  ENVIRONMENT "CC=/nonexistent/cc;XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/glue-cache")
set_tests_properties(embed/glue/none PROPERTIES LABELS "embed;ffi" PASS_REGULAR_EXPRESSION "failed to compile with /nonexistent/cc"
  ENVIRONMENT "CC=/nonexistent/cc;XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/glue-cache")
# two plugins, each with libfunk inside and only plugin_run exported, loaded RTLD_LOCAL
foreach(p a b)
  add_library(embed_plugin_${p} MODULE embed/plugin.c)
  target_link_libraries(embed_plugin_${p} PRIVATE libfunk)
  if(APPLE)
    target_link_options(embed_plugin_${p} PRIVATE -Wl,-exported_symbol,_plugin_run)
  else()
    target_link_options(embed_plugin_${p} PRIVATE ${FUNK_EXCLUDE_LIBS})
  endif()
endforeach()
# ... and one exporting what libfunk exports
add_library(embed_exports MODULE embed/plugin.c)
target_link_libraries(embed_exports PRIVATE libfunk)
funk_test(embed/exports embed exports $<TARGET_FILE:embed_exports>)
add_executable(embed_plugins embed/plugins.c)
target_link_libraries(embed_plugins PRIVATE ${CMAKE_DL_LIBS})
if(FUNK_SANITIZE) # the modules carry the sanitizer's runtime: macOS wants it in the host from the start
  target_compile_options(embed_plugins PRIVATE -fsanitize=${FUNK_SANITIZE})
  target_link_options(embed_plugins PRIVATE -fsanitize=${FUNK_SANITIZE})
endif()
funk_test(embed/plugin "embed;ffi" plugins $<TARGET_FILE:embed_plugins> $<TARGET_FILE:embed_plugin_a> $<TARGET_FILE:embed_plugin_b>
  tests/embed/plugin.fk -Itests/ffi -Itests/embed -L$<TARGET_FILE_DIR:fkt> -lfkt)
# installed elsewhere, then run
add_test(NAME cli/install COMMAND tests/install.sh ${CMAKE_COMMAND} ${PROJECT_BINARY_DIR} WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(cli/install PROPERTIES LABELS "cli;hosts" TIMEOUT 120 PASS_REGULAR_EXPRESSION "^PASS\n$")
# installed, then found by a host's CMake
set(PKG ${CMAKE_CURRENT_BINARY_DIR}/package)
add_test(NAME embed/package COMMAND sh -c "rm -rf \"$0\" && \"$1\" --install \"$2\" --prefix \"$0/inst\" >/dev/null && \"$1\" -S \"$3\" -B \"$0/b\" -DCMAKE_PREFIX_PATH=\"$0/inst\" -DFUNK_VERSION=$4 >/dev/null && \"$1\" --build \"$0/b\" >/dev/null && \"$0/b/host\" && \"$0/b/graphhost\""
  ${PKG} ${CMAKE_COMMAND} ${PROJECT_BINARY_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/embed/package ${PROJECT_VERSION})
set_tests_properties(embed/package PROPERTIES LABELS embed TIMEOUT 300
  PASS_REGULAR_EXPRESSION "^55\nonsets 4\ndiagnostic 0 <host>:1:5 [^\n]*`nosuch`[^\n]*\ngraph 0.25\n$")
foreach(n signals output interrupt memory overflow session sessions compile_limit kernels teardown specialize rollback inflight defined nested cache_race typed)
  add_executable(embed_${n} embed/${n}.c)
  target_link_libraries(embed_${n} PRIVATE libfunk)
  if(FUNK_SANITIZE)
    target_compile_options(embed_${n} PRIVATE -fsanitize=${FUNK_SANITIZE} -fno-sanitize-recover=all)
    target_link_options(embed_${n} PRIVATE -fsanitize=${FUNK_SANITIZE})
  endif()
endforeach()
add_test(NAME embed/signals COMMAND embed_signals)
add_test(NAME embed/signals/stress COMMAND embed_signals)
set_tests_properties(embed/signals embed/signals/stress PROPERTIES LABELS embed TIMEOUT 300
  PASS_REGULAR_EXPRESSION "host handler: 3 faults, page 3\nafter funk_free: host handler\nlate, after funk_free: late handler\nlate, after a second session: late handler, 2 late faults, 5 faults\n")
set_tests_properties(embed/signals/stress PROPERTIES ENVIRONMENT FUNK_GCSTRESS=1)
add_executable(embed_compiler_bug embed/compiler_bug.c)
target_link_libraries(embed_compiler_bug PRIVATE libfunk_hooks)
if(FUNK_SANITIZE)
  target_compile_options(embed_compiler_bug PRIVATE -fsanitize=${FUNK_SANITIZE} -fno-sanitize-recover=all)
  target_link_options(embed_compiler_bug PRIVATE -fsanitize=${FUNK_SANITIZE})
endif()
add_test(NAME embed/compiler_bug COMMAND sh -c "\"$<TARGET_FILE:embed_compiler_bug>\" tests/embed/compiler_bug.fk 2>&1"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(embed/compiler_bug PROPERTIES LABELS embed TIMEOUT 120
  PASS_REGULAR_EXPRESSION "^ok   -\nfunk: internal compiler error at fuse.c:[0-9]+\nfail -\n<test>:1:1: error: variable not in scope: `fkTestBug`\nfail -\nok   10\nfunk: internal compiler error at cgen.c:[0-9]+\nemit-c: none\nok   6\n$")
add_test(NAME embed/defined
  COMMAND sh -c "\"$<TARGET_FILE:embed_defined>\" tests/embed/defined.fk 2>/dev/null | diff tests/embed/defined.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(embed/defined PROPERTIES LABELS embed TIMEOUT 120)
add_test(NAME embed/typed COMMAND sh -c "\"$<TARGET_FILE:embed_typed>\" | diff tests/embed/typed.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(embed/typed PROPERTIES LABELS embed TIMEOUT 120)
add_test(NAME embed/nested COMMAND sh -c "\"$<TARGET_FILE:embed_nested>\" \"$0\" 2>/dev/null" ${CMAKE_CURRENT_SOURCE_DIR}/embed)
set_tests_properties(embed/nested PROPERTIES LABELS "embed;ffi" TIMEOUT 120
  ENVIRONMENT "XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/nested-cache"
  PASS_REGULAR_EXPRESSION "^ok   -\nok   -\nok   -\nok   2\nfail -\nnested funk_eval: refused\nok   7\nok   4\nhost continues, status 0\n$")
add_test(NAME embed/cache_race COMMAND sh -c "rm -rf \"$1\" && \"$0\" tests/embed/cache_race.fk \"$1\" 2>/dev/null"
  $<TARGET_FILE:embed_cache_race> ${CMAKE_CURRENT_BINARY_DIR}/cache-race WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(embed/cache_race PROPERTIES LABELS "embed;ffi" TIMEOUT 300 PASS_REGULAR_EXPRESSION "^failed loads: 0 of 18\n$")
add_test(NAME embed/inflight COMMAND embed_inflight)
set_tests_properties(embed/inflight PROPERTIES LABELS embed TIMEOUT 60
  PASS_REGULAR_EXPRESSION "^written before funk_free returned: yes\nfunk_free waited: yes\na claim after funk_free: none\n$")
add_test(NAME embed/rollback COMMAND embed_rollback tests/embed/rollback_a.fk tests/embed/rollback_b.fk WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(embed/rollback PROPERTIES LABELS embed TIMEOUT 300 PASS_REGULAR_EXPRESSION "ok_three: yes, ok_one: no\n$")
add_test(NAME embed/specialize COMMAND embed_specialize tests/embed/specialize.fk WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(embed/specialize PROPERTIES LABELS embed TIMEOUT 300 PASS_REGULAR_EXPRESSION "^specialized after 3000 inputs\n$")
add_test(NAME embed/teardown COMMAND embed_teardown tests/embed/teardown.fk -Itests/ffi -L$<TARGET_FILE_DIR:fkt> -lfkt
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(embed/teardown PROPERTIES LABELS "embed;ffi" TIMEOUT 120
  ENVIRONMENT "XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/cache" PASS_REGULAR_EXPRESSION "^0\nfreed while sending\nnext session: 2\n$")
# stdout only: anything funk_output should have collected would show here
add_test(NAME embed/output
  COMMAND sh -c "\"$<TARGET_FILE:embed_output>\" 2>/dev/null | diff tests/embed/output.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(embed/output PROPERTIES LABELS embed TIMEOUT 300)
add_test(NAME embed/session
  COMMAND sh -c "\"$<TARGET_FILE:embed_session>\" | diff tests/embed/session.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(embed/session PROPERTIES LABELS embed TIMEOUT 300)
add_test(NAME embed/kernels
  COMMAND sh -c "\"$<TARGET_FILE:embed_kernels>\" | diff tests/embed/kernels.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(embed/kernels PROPERTIES LABELS "embed;kernels" TIMEOUT 300 ENVIRONMENT "XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/kernels-cache")
add_test(NAME embed/sessions
  COMMAND sh -c "\"$<TARGET_FILE:embed_sessions>\" | diff tests/embed/sessions.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
add_test(NAME embed/sessions/stress
  COMMAND sh -c "\"$<TARGET_FILE:embed_sessions>\" | diff tests/embed/sessions.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(embed/sessions embed/sessions/stress PROPERTIES LABELS embed TIMEOUT 300)
set_tests_properties(embed/sessions/stress PROPERTIES ENVIRONMENT FUNK_GCSTRESS=1 LABELS "embed;stress")
# libfunk's writable variables against an allow-list; its sources again at -O0,
# where clang merges no globals into one symbol
set(FUNK_SRC ${PROJECT_SOURCE_DIR}/projects/funk/src)
add_library(libfunk_globals OBJECT ${FUNK_SRC}/driver.c ${FUNK_SRC}/util.c ${FUNK_SRC}/lex.c ${FUNK_SRC}/parse.c
  ${FUNK_SRC}/check.c ${FUNK_SRC}/elab.c ${FUNK_SRC}/fuse.c ${FUNK_SRC}/resolve.c ${FUNK_SRC}/qualify.c ${FUNK_SRC}/interp.c
  ${FUNK_SRC}/cgen.c ${FUNK_SRC}/ffi.c ${FUNK_SRC}/rt.c)
target_compile_definitions(libfunk_globals PRIVATE FUNK_VERSION="${PROJECT_VERSION}" FK_SESSIONS)
target_compile_options(libfunk_globals PRIVATE -O0)
add_test(NAME embed/globals
  COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/embed/globals.sh ${CMAKE_CURRENT_SOURCE_DIR}/embed/globals.allow $<TARGET_OBJECTS:libfunk_globals>
  COMMAND_EXPAND_LISTS)
set_tests_properties(embed/globals PROPERTIES LABELS embed TIMEOUT 60)
add_test(NAME embed/compile_limit
  COMMAND sh -c "\"$<TARGET_FILE:embed_compile_limit>\" 2>/dev/null")
set_tests_properties(embed/compile_limit PROPERTIES LABELS embed TIMEOUT 120 PASS_REGULAR_EXPRESSION "^ok\n$")
add_test(NAME embed/interrupt
  COMMAND sh -c "\"$<TARGET_FILE:embed_interrupt>\" 2>/dev/null | diff tests/embed/interrupt.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(embed/interrupt PROPERTIES LABELS embed TIMEOUT 300)
foreach(t overflow overflow/stress)
  add_test(NAME embed/${t}
    COMMAND sh -c "\"$<TARGET_FILE:embed_overflow>\" tests/embed/overflow.fk 2>&1 | diff tests/embed/overflow.expected -"
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
endforeach()
set_tests_properties(embed/overflow embed/overflow/stress PROPERTIES LABELS "embed;ffi" TIMEOUT 300)
set_tests_properties(embed/overflow/stress PROPERTIES ENVIRONMENT FUNK_GCSTRESS=1)
if(NOT FUNK_SANITIZE) # sanitizers define malloc themselves
  add_executable(embed_overflow_malloc embed/overflow.c)
  target_compile_definitions(embed_overflow_malloc PRIVATE HOST_MALLOC)
  target_link_libraries(embed_overflow_malloc PRIVATE libfunk)
  add_test(NAME embed/overflow/malloc
    COMMAND sh -c "\"$<TARGET_FILE:embed_overflow_malloc>\" tests/embed/overflow.fk 2>&1"
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
  set_tests_properties(embed/overflow/malloc PROPERTIES LABELS "embed;ffi" TIMEOUT 300
    PASS_REGULAR_EXPRESSION "hook: stack overflow, ctx set\nruntime error: stack overflow\n$")
endif()
add_test(NAME embed/memory
  COMMAND sh -c "\"$<TARGET_FILE:embed_memory>\" 2>&1 | diff tests/embed/memory.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
add_test(NAME embed/memory/stress
  COMMAND sh -c "\"$<TARGET_FILE:embed_memory>\" 2>&1 | diff tests/embed/memory.expected -"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(embed/memory embed/memory/stress PROPERTIES LABELS embed TIMEOUT 300)
set_tests_properties(embed/memory/stress PROPERTIES ENVIRONMENT FUNK_GCSTRESS=1)

# Benchmarks Game programs (bench/game) at their small n, against the
# Game's output files
# regex-redux and pidigits use PCRE2 and GMP; they run only where found
set(LIB_HINTS /opt/homebrew /usr/local)
find_path(PCRE_INCLUDE pcre2.h HINTS ${LIB_HINTS} PATH_SUFFIXES include)
find_library(PCRE_LIB pcre2-8 HINTS ${LIB_HINTS} PATH_SUFFIXES lib)
find_path(GMP_INCLUDE gmp.h HINTS ${LIB_HINTS} PATH_SUFFIXES include)
find_library(GMP_LIB gmp HINTS ${LIB_HINTS} PATH_SUFFIXES lib)
file(GLOB games RELATIVE ${PROJECT_SOURCE_DIR} CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/bench/game/*.fk)
foreach(f ${games})
  get_filename_component(n ${f} NAME_WE)
  set(flags)
  if(n STREQUAL "regexredux" OR n STREQUAL "pidigits")
    set(lib PCRE)
    if(n STREQUAL "pidigits")
      set(lib GMP)
    endif()
    if(NOT ${lib}_INCLUDE OR NOT ${lib}_LIB)
      message(STATUS "No ${lib}: the ${n} tests are skipped")
      continue()
    endif()
    get_filename_component(libdir ${${lib}_LIB} DIRECTORY)
    set(flags -I bench/game -I ${${lib}_INCLUDE} -L ${libdir}) # bench/game: pcre2_8.h
  endif()
  foreach(mode interp compiled types wall)
    funk_test(game/${n}/${mode} game run ${f} ${mode} ${flags})
  endforeach()
endforeach()

# under constant incremental collection, which checks every cycle's marks
foreach(n gc gcbarrier gcdeep)
  foreach(mode interp compiled)
    funk_test(stress/${n}/${mode} stress run tests/run/${n}.fk stress-${mode})
  endforeach()
endforeach()
funk_test(gcstats gc run tests/run/gc.fk gcstats)

file(GLOB errors RELATIVE ${PROJECT_SOURCE_DIR} CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/tests/errors/*.fk)
foreach(f ${errors})
  get_filename_component(n ${f} NAME_WE)
  funk_test(error/${n} error error ${f})
endforeach()

file(GLOB repls RELATIVE ${PROJECT_SOURCE_DIR} CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/tests/repl/*.in)
foreach(f ${repls})
  get_filename_component(n ${f} NAME_WE)
  funk_test(repl/${n} repl repl ${f})
endforeach()

# A library outside the default search paths, found with -I, -L and -l
add_library(fkt STATIC ffi/fkt.c)
set_target_properties(fkt PROPERTIES POSITION_INDEPENDENT_CODE ON)
set(LINK -I tests/ffi -L $<TARGET_FILE_DIR:fkt> -lfkt)
foreach(n link callback ring)
  foreach(mode interp compiled)
    funk_test(ffi/${n}/${mode} ffi run tests/ffi/${n}.fk ${mode} ${LINK})
  endforeach()
endforeach()
# a C call that has the kernel write its stack while a cycle's snapshot is read-only
foreach(mode interp compiled)
  funk_test(ffi/efault/${mode} "ffi;stress" run tests/ffi/efault.fk stress-${mode} ${LINK})
endforeach()
# exports called from the library's thread while funk collects
foreach(n export control)
  funk_test(ffi/${n}/compiled ffi run tests/ffi/${n}.fk compiled ${LINK})
  funk_test(ffi/${n}/stress-compiled "ffi;stress" run tests/ffi/${n}.fk stress-compiled ${LINK})
endforeach()
# the export's thread against the collector's, under ThreadSanitizer, where the compiler has it
include(CheckCSourceCompiles)
set(CMAKE_REQUIRED_FLAGS -fsanitize=thread)
set(CMAKE_REQUIRED_LINK_OPTIONS -fsanitize=thread)
check_c_source_compiles("int main(void) { return 0; }" HAVE_TSAN)
unset(CMAKE_REQUIRED_FLAGS)
unset(CMAKE_REQUIRED_LINK_OPTIONS)
if(HAVE_TSAN)
  funk_test(ffi/export/tsan-compiled "ffi;stress;tsan" run tests/ffi/export.fk tsan-compiled ${LINK})
else()
  message(STATUS "No -fsanitize=thread: the tsan test is skipped")
endif()
# lib/pattern.fk's scheduler: a ring to an export on the paced audio host
foreach(mode compiled stress-compiled)
  funk_test(ffi/sched/${mode} "ffi;lib" run tests/ffi/sched.fk ${mode} ${LINK} -M lib)
endforeach()
if(HAVE_TSAN)
  funk_test(ffi/sched/tsan-compiled "ffi;lib;stress;tsan" run tests/ffi/sched.fk tsan-compiled ${LINK} -M lib)
endif()
# exports without the runtime, loaded by a C host (docs/dev/audio.md, D)
funk_test(kernels/chain "ffi;kernels" kernels tests/kernels/chain.fk tests/kernels/host.c)
funk_test(kernels/exact "ffi;kernels" kernels tests/kernels/exact.fk tests/kernels/exact.c)
# ... run as a graph by projects/funkgraph, swapped while an audio thread renders
set(GRAPH kernels tests/kernels/chain.fk tests/kernels/graph.c projects/funkgraph/graph.c projects/funkgraph/events.c projects/funkgraph/voices.c projects/funkgraph/table.c ${MDAPIANO_C} -Iprojects/funkgraph -lpthread -lm)
funk_test(kernels/graph "ffi;kernels" ${GRAPH})
set(TABLES kernels lib/kernels.fk tests/kernels/tables.c projects/funkgraph/graph.c projects/funkgraph/events.c projects/funkgraph/voices.c projects/funkgraph/table.c ${MDAPIANO_C} -Iprojects/funkgraph -lpthread -lm)
funk_test(kernels/tables "ffi;kernels" ${TABLES})
set(TEMPLATES kernels lib/kernels.fk tests/kernels/templates.c projects/funkgraph/graph.c projects/funkgraph/events.c projects/funkgraph/voices.c projects/funkgraph/table.c ${MDAPIANO_C} -Iprojects/funkgraph -lpthread -lm)
funk_test(kernels/templates "ffi;kernels" ${TEMPLATES})
funk_test(kernels/zita "ffi;kernels" kernels lib/kernels.fk tests/kernels/zita.c projects/funkgraph/graph.c projects/funkgraph/events.c projects/funkgraph/voices.c projects/funkgraph/table.c ${MDAPIANO_C} -Iprojects/funkgraph -Itests/kernels -lpthread -lm)
# ... allocating, freeing and locking nothing on the audio thread (tests/noalloc.c, inserted)
if(TARGET noalloc)
  funk_test(kernels/noalloc "ffi;kernels" kernels lib/kernels.fk tests/kernels/noalloc.c projects/funkgraph/graph.c projects/funkgraph/events.c projects/funkgraph/voices.c projects/funkgraph/table.c ${MDAPIANO_C} -Iprojects/funkgraph -lpthread -lm)
  set_tests_properties(kernels/noalloc PROPERTIES ENVIRONMENT "FUNK=$<TARGET_FILE:funk>;NOALLOC_LIB=$<TARGET_FILE:noalloc>")
endif()
# ... built from funk by lib/graph.fk
set(FUNKGRAPH -M lib -I projects/funkgraph -L $<TARGET_FILE_DIR:funkgraph> -lfunkgraph)
funk_test(kernels/build "ffi;kernels;lib" kernels tests/kernels/chain.fk tests/kernels/build.fk ${FUNKGRAPH})
funk_test(kernels/dupname "ffi;kernels;lib" error tests/kernels/dupname.fk ${FUNKGRAPH})
funk_test(kernels/widths "ffi;kernels;lib" error tests/kernels/widths.fk ${FUNKGRAPH})
# lib/dsp.fk over lib/kernels.fk
funk_test(kernels/ugens "ffi;kernels;lib" kernels lib/kernels.fk tests/kernels/ugens.fk ${FUNKGRAPH})
# ... as events made from templates (docs/dev/dirt-sound.md)
funk_test(kernels/events "ffi;kernels;lib" kernels lib/kernels.fk tests/kernels/events.fk ${FUNKGRAPH})
set(CMAKE_REQUIRED_FLAGS -fsanitize=address)
set(CMAKE_REQUIRED_LINK_OPTIONS -fsanitize=address)
check_c_source_compiles("int main(void) { return 0; }" HAVE_ASAN)
unset(CMAKE_REQUIRED_FLAGS)
unset(CMAKE_REQUIRED_LINK_OPTIONS)
foreach(san address thread)
  if((san STREQUAL address AND HAVE_ASAN) OR (san STREQUAL thread AND HAVE_TSAN))
    funk_test(kernels/graph/${san} "ffi;kernels;stress" ${GRAPH})
    set_tests_properties(kernels/graph/${san} PROPERTIES ENVIRONMENT "FUNK=$<TARGET_FILE:funk>;HOST_CFLAGS=-fsanitize=${san}")
    funk_test(kernels/tables/${san} "ffi;kernels;stress" ${TABLES})
    set_tests_properties(kernels/tables/${san} PROPERTIES ENVIRONMENT "FUNK=$<TARGET_FILE:funk>;HOST_CFLAGS=-fsanitize=${san}")
    funk_test(kernels/templates/${san} "ffi;kernels;stress" ${TEMPLATES})
    set_tests_properties(kernels/templates/${san} PROPERTIES ENVIRONMENT "FUNK=$<TARGET_FILE:funk>;HOST_CFLAGS=-fsanitize=${san}")
  endif()
endforeach()

foreach(n cberror cbthread)
  funk_test(ffi/${n} ffi error tests/ffi/${n}.fk ${LINK})
endforeach()

# Tidal's OSC /ctrl and MIDI CC into a host's controls (projects/funkgraph/controls.h)
add_executable(test_controls kernels/controls.c ${PROJECT_SOURCE_DIR}/projects/funkgraph/controls.c)
target_include_directories(test_controls PRIVATE ${PROJECT_SOURCE_DIR}/projects/funkgraph)
add_test(NAME kernels/controls COMMAND sh -c "\"$<TARGET_FILE:test_controls>\" | diff tests/kernels/controls.expected -" WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(kernels/controls PROPERTIES LABELS kernels)

# examples/tidal's patches are tests/tidal/ports.fk's (tests/tidal/examples.py)
find_program(PYTHON3 python3)
if(PYTHON3)
  add_test(NAME lib/tidal-examples COMMAND ${PYTHON3} -I tests/tidal/examples.py WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
  # funk-live --dirt's handshake, against a stand-in for SuperDirt, in real time
  add_test(NAME hosts/dirt-handshake COMMAND ${PYTHON3} -I tests/hosts/dirt_handshake.py $<TARGET_FILE:funk-live> WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
  set_tests_properties(hosts/dirt-handshake PROPERTIES LABELS hosts TIMEOUT 60)
  set_tests_properties(lib/tidal-examples PROPERTIES LABELS lib)
else()
  message(STATUS "No python3: lib/tidal-examples and lib/tidal-patches are skipped")
endif()

# funk's sample events against scsynth's, rendering SuperDirt's own SynthDefs
# (tests/dirt/oracle.py); skipped without the SuperDirt quark
find_program(SCLANG sclang HINTS /Applications/SuperCollider.app/Contents/MacOS)
if(SCLANG AND PYTHON3)
  # in 4 shards: the 123 cases took 468 s in one, interpreted, and passed 600 s under -j
  foreach(i 0 1 2 3)
    add_test(NAME lib/dirt-scsynth/${i} COMMAND ${PYTHON3} -I tests/dirt/oracle.py ${SCLANG} $<TARGET_FILE:funk> $<TARGET_FILE:funkdsp>
      ${CMAKE_CURRENT_BINARY_DIR}/dirt/${i} -- ${FUNKGRAPH} WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
    set_tests_properties(lib/dirt-scsynth/${i} PROPERTIES LABELS lib TIMEOUT 600 SKIP_RETURN_CODE 77 ENVIRONMENT ORACLE_SHARD=${i}/4)
  endforeach()
  # tests/tidal/ports.fk's patches, with Dirt-Samples, against SuperDirt (docs/dev/dirt-acceptance.md)
  add_test(NAME lib/dirt-patches COMMAND ${PYTHON3} -I tests/dirt/oracle.py ${SCLANG} $<TARGET_FILE:funk> $<TARGET_FILE:funkdsp>
    ${CMAKE_CURRENT_BINARY_DIR}/dirt-patches -- ${FUNKGRAPH} WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
  set_tests_properties(lib/dirt-patches PROPERTIES LABELS lib TIMEOUT 300 SKIP_RETURN_CODE 77 ENVIRONMENT ORACLE_SET=patches)
  # lib/synthdefs.fk is what tests/dirt/synthdefs.scd writes from SuperDirt's SynthDefs
  add_test(NAME lib/synthdefs COMMAND sh -c "out=\"${CMAKE_CURRENT_BINARY_DIR}/synthdefs.fk\"; \"${SCLANG}\" tests/dirt/synthdefs.scd \"$out\" $(sed -n 's/^--   sclang tests.dirt.synthdefs.scd lib.synthdefs.fk //p' lib/synthdefs.fk) >/dev/null 2>&1; r=$?; [ $r = 2 ] && exit 77; [ $r = 0 ] || exit $r; diff lib/synthdefs.fk \"$out\""
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
  set_tests_properties(lib/synthdefs PROPERTIES LABELS lib TIMEOUT 120 SKIP_RETURN_CODE 77)
else()
  message(STATUS "No sclang (set SCLANG) or python3: lib/dirt-scsynth is skipped")
endif()

# the combinators against Tidal, where ghc has the tidal package (tests/tidal/compare.sh)
find_program(GHC ghc)
find_program(GHC_PKG ghc-pkg)
if(GHC AND GHC_PKG)
  execute_process(COMMAND ${GHC_PKG} field tidal-core version RESULT_VARIABLE TIDAL_MISSING OUTPUT_QUIET ERROR_QUIET)
endif()
if(GHC AND GHC_PKG AND TIDAL_MISSING EQUAL 0)
  add_test(NAME lib/tidal COMMAND sh tests/tidal/compare.sh ${GHC} $<TARGET_FILE:funk> ${CMAKE_CURRENT_BINARY_DIR}/tidal WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
  set_tests_properties(lib/tidal PROPERTIES LABELS lib TIMEOUT 600)
  # Tidal's example patches against their port (tests/tidal/patches.sh)
  if(PYTHON3)
    add_test(NAME lib/tidal-patches COMMAND sh tests/tidal/patches.sh ${GHC} $<TARGET_FILE:funk> ${PYTHON3} ${CMAKE_CURRENT_BINARY_DIR}/tidal-patches WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
    set_tests_properties(lib/tidal-patches PROPERTIES LABELS lib TIMEOUT 600)
    # Tidal's doc examples through funk-live --dirt (tests/tidal/docs.sh)
    add_test(NAME lib/tidal-docs COMMAND sh tests/tidal/docs.sh ${GHC} $<TARGET_FILE:funk-live> ${PYTHON3} ${CMAKE_CURRENT_BINARY_DIR}/tidal-docs WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
    set_tests_properties(lib/tidal-docs PROPERTIES LABELS lib TIMEOUT 600)
  endif()
  # funk-live --dirt's messages against Tidal's toOSC (tests/tidal/dirt.sh)
  add_test(NAME lib/tidal-dirt COMMAND sh tests/tidal/dirt.sh ${GHC} $<TARGET_FILE:funk-live> ${CMAKE_CURRENT_BINARY_DIR}/tidal-dirt WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
  set_tests_properties(lib/tidal-dirt PROPERTIES LABELS lib TIMEOUT 600)
else()
  message(STATUS "No ghc with the tidal package: lib/tidal is skipped")
endif()

include(CheckIncludeFile)
check_include_file(sqlite3.h HAVE_SQLITE3_H)
if(HAVE_SQLITE3_H)
  foreach(mode interp compiled)
    funk_test(ffi/sqlite/${mode} "ffi;sqlite" run tests/ffi/sqlite.fk ${mode})
  endforeach()
else()
  message(STATUS "No sqlite3.h: the sqlite tests are skipped")
endif()

# exit status 0 on success, 1 on a failing program, 2 on a usage error;
# the first line of output, unless -. Arguments are separated by ^.
set(clis
  "0|-|--version"
  "0|-|help^build"
  "0|3|-e^1 + 2"
  "0|[2,4]|eval^map (* 2) [1, 2]"
  "1|-|eval^1 +"
  "0|-|check^tests/run/strings.fk"
  "1|-|check^tests/errors/loc_case.fk"
  "2|-|biuld^x.fk"
  "2|-|run"
  "2|-|build^tests/run/strings.fk^-Ofast"
  "2|-|emit-c^tests/run/strings.fk^-x"
  "1|funk: tests/run/strings.fk: no `foreign export` to compile|emit-c^tests/run/strings.fk^--kernels"
  "1|funk: tests/kernels/alloc.fk: `digits`, a top-level value an export reads, may allocate or fail: the primitive `primShowInt`, at 6:18 in `digits`|emit-c^tests/kernels/alloc.fk^--kernels"
  "2|-|build^tests/run/strings.fk^--kernels"
  "0|/* link: -lm */|emit-c^tests/kernels/chain.fk^--kernels"
  "0|/* link: -lsqlite3 -lm */|emit-c^tests/kernels/libs.fk^--kernels"
  "1|-|run^tests/run/no-such-file.fk")
set(i 0)
foreach(c ${clis})
  string(REPLACE "|" ";" c "${c}")
  string(REPLACE "^" ";" c "${c}")
  list(POP_FRONT c status out)
  list(GET c 0 first)
  math(EXPR i "${i} + 1")
  funk_test(cli/${i}${first} cli cli ${status} ${out} ${c})
endforeach()

funk_test(cli/compile_limit cli cli 1 "<prelude>:0:0: error: the compiler exceeded its memory limit (FK_COMPILE_LIMIT, default 2 GiB)" check tests/run/ho_chain.fk)
set_property(TEST cli/compile_limit APPEND PROPERTY ENVIRONMENT FK_COMPILE_LIMIT=1000)
# FK_DUMP prints a pass's output; FK_SKIP and FK_DUMP name no unknown pass (pipeline.c)
add_test(NAME cli/pipeline_dump COMMAND sh -c "FK_DUMP=elab,fuse \"$<TARGET_FILE:funk>\" check tests/pipeline/dump.fk 2>&1"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(cli/pipeline_dump PROPERTIES LABELS cli
  PASS_REGULAR_EXPRESSION "^-- tests/pipeline/dump.fk: after elab\nsq = [^\n]*\n  \\(\\* [^\n]*\n(.*\n)?main = \\(primPrintInt \\(sum@Int \\(map sq@Int .*-- tests/pipeline/dump.fk: after fuse\n.*main = \\(primPrintInt \\(main/[$]f[0-9]+ 1 0\\)\\)\n")
add_test(NAME cli/pipeline_unknown COMMAND sh -c "FK_SKIP=fuse,lfit \"$<TARGET_FILE:funk>\" check tests/pipeline/dump.fk 2>&1"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(cli/pipeline_unknown PROPERTIES LABELS cli PASS_REGULAR_EXPRESSION "^funk: FK_SKIP: no pass `lfit`\n")
# A cache directory others can write is refused, as dlopen would load what they put there.
set(unsafe_cache ${CMAKE_CURRENT_BINARY_DIR}/unsafe_cache)
add_test(NAME cli/ffi_cache_unsafe
  COMMAND sh -c "mkdir -p '${unsafe_cache}/funk/ffi' && chmod 777 '${unsafe_cache}/funk/ffi' && XDG_CACHE_HOME='${unsafe_cache}' \"$<TARGET_FILE:funk>\" run tests/run/ffi.fk 2>&1"
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
set_tests_properties(cli/ffi_cache_unsafe PROPERTIES LABELS cli
  PASS_REGULAR_EXPRESSION "cannot use [^\n]*unsafe_cache/funk/ffi, or a directory above it, for compiled C: it must be a directory you own that others cannot write")

# Under AddressSanitizer (FUNK_SANITIZE=address), what ASan itself changes:
# - run/overflow/interp and /plain: ASan prints a warning when a longjmp leaves funk's large stack
#   (rt.c, fk_unwinding), into the output the test compares;
# - embed/memory: its limits are of resident memory, which ASan's shadow memory exceeds;
# - embed/sessions: freed memory waits in ASan's quarantine, so it measures without one.
# LeakSanitizer is off: funk frees a session's memory, not the process's at exit.
if(FUNK_SANITIZE MATCHES "address")
  # embed/overflow: ASan defines malloc, in the test's own image where it links statically, so nothing recovers there
  set_tests_properties(embed/overflow embed/overflow/stress PROPERTIES DISABLED TRUE)
  set_tests_properties(run/overflow/interp run/overflow/plain embed/memory embed/memory/stress PROPERTIES DISABLED TRUE)
  set_tests_properties(embed/sessions PROPERTIES ENVIRONMENT "ASAN_OPTIONS=detect_leaks=0:quarantine_size_mb=0")
  set_tests_properties(embed/sessions/stress PROPERTIES ENVIRONMENT "ASAN_OPTIONS=detect_leaks=0:quarantine_size_mb=0;FUNK_GCSTRESS=1")
endif()

# Under ThreadSanitizer (FUNK_SANITIZE=thread), what TSan itself changes:
# - deep recursion: TSan's per-thread shadow call stack is a fixed size, and its runtime
#   faults past it (in __tsan::TraceSwitchPartImpl) before funk's stack overflows; at
#   about 30,000 levels in the interpreter on an M1;
# - embed/memory: its limits are of resident memory, which TSan's shadow memory exceeds.
if(FUNK_SANITIZE MATCHES "thread")
  set_tests_properties(run/gc/interp run/gcdeep/interp run/overflow/interp run/reuse/interp run/stress/interp
    run/trmc/interp run/gc/plain run/gcdeep/plain run/overflow/plain run/reuse/plain run/stress/plain run/trmc/plain
    stress/gc/interp stress/gcdeep/interp error/stack_overflow ffi/efault/interp
    embed/interrupt embed/overflow embed/overflow/stress embed/memory embed/memory/stress PROPERTIES DISABLED TRUE)
endif()
