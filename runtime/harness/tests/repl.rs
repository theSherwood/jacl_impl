//! The JACL shell's REPL (jacl_impl#204): a line compiled in the shell, by the compiler linked into
//! its image, and run in the shell's own domain on the §22 Jit capability.

use std::path::Path;

const SPIKE_JACL: &str = concat!(
    env!("CARGO_MANIFEST_DIR"),
    "/tests/services/repl_spike.jacl"
);

/// What `repl_spike.jacl` prints: each line's value, two macros' expansions among them; a macro
/// whose body does not compile refused, new or redefined, and the lines after expanding as before;
/// the last line's compile error; a macro that calls the syntax builtins; and a line a failing
/// statement ends, before the `set` after it runs; and `def {..}` of a struct an earlier line
/// declared, and of one its own line declares.
const SPIKE_OUT: &str = "41\nnil\n42\n0\n2\n2\n<closure>\n7\n\
    nil\n[Point x 3 y 4]\n7\nnil\n30\n[Point x 3 y 4]\n\
    nil\n42\nnil\n42\n\
    <error: codegen: unsupported command head 'nope'>\n\
    <error: codegen: unsupported command head 'bad'>\n\
    <error: codegen: unsupported command head 'nope'>\n\
    3\n\
    <error: codegen: unsupported command head 'nope'>\n\
    nil\n3\n\
    0\n<error: stop>\n0\n\
    11\n3\n";

#[test]
fn a_repl_line_sees_what_earlier_lines_defined() {
    let (image, _) =
        jacl_runtime_harness::repl::shell_image(Path::new(SPIKE_JACL), false).expect("the image");
    let mut failed = Vec::new();
    for backend in [
        temen_run::Backend::Bytecode,
        temen_run::Backend::Jit,
    ] {
        let inst = temen_run::instantiate(image.clone()).expect("instantiate the shell");
        match inst.run(backend, &temen_run::RunConfig::default()) {
            Ok(run) if run.stdout == SPIKE_OUT.as_bytes() => {}
            Ok(run) => {
                let out = String::from_utf8_lossy(&run.stdout);
                println!("{backend:?}: {:?}\n{out}", run.outcome);
                failed.push(backend);
            }
            Err(e) => {
                println!("{backend:?}: {e}");
                failed.push(backend);
            }
        }
    }
    assert!(failed.is_empty(), "failed on {failed:?}");
}

#[test]
fn a_line_yields_at_its_loops() {
    // #218: a line's loops are job-control points, once a slice of their headers has run. The
    // line's task yields there, so a task it started runs while it loops; and a generator's loop,
    // on a fiber of its own, yields only its elements.
    let path = concat!(
        env!("CARGO_MANIFEST_DIR"),
        "/tests/services/repl_loops.jacl"
    );
    let (image, _) =
        jacl_runtime_harness::repl::shell_image(Path::new(path), false).expect("the image");
    for backend in [
        temen_run::Backend::Bytecode,
        temen_run::Backend::Jit,
    ] {
        let inst = temen_run::instantiate(image.clone()).expect("instantiate the shell");
        let run = inst
            .run(backend, &temen_run::RunConfig::default())
            .expect("run");
        assert_eq!(
            String::from_utf8_lossy(&run.stdout),
            "1\n40000\n",
            "{backend:?}: {:?}",
            run.outcome
        );
    }
}

#[test]
fn a_session_outlasts_the_jit_tables() {
    // 1,000 lines, each compiled into a unit of its own. A line's compiled code is a capability,
    // and the capability table holds 1,024 (temen §22), so the REPL gives each up once its unit is
    // installed; and the dispatch table has room for about 700 units, so a line that leaves
    // nothing referring to its code gives its slot back once it returns. A line that defines a
    // proc keeps its own, so the next line calls it.
    let path = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/services/repl_long.jacl");
    let (image, _) =
        jacl_runtime_harness::repl::shell_image(Path::new(path), false).expect("the image");
    let inst = temen_run::instantiate(image).expect("instantiate the shell");
    let run = inst
        .run(temen_run::Backend::Jit, &temen_run::RunConfig::default())
        .expect("run");
    assert_eq!(
        String::from_utf8_lossy(&run.stdout),
        "1000\n7\n",
        "{:?}",
        run.outcome
    );
}

#[test]
fn a_session_redefines_a_proc_past_the_dispatch_table() {
    // #215: 1,000 definitions of one proc, each called after it, where the dispatch table has room
    // for about 700 units' slots: the REPL frees the units nothing reaches any more. Old units that
    // something still reaches keep working: a closure kept under another name, a proc and a line
    // each running in a task, which make closures after the table has turned over.
    let path = concat!(
        env!("CARGO_MANIFEST_DIR"),
        "/tests/services/repl_redefine.jacl"
    );
    let (image, _) =
        jacl_runtime_harness::repl::shell_image(Path::new(path), false).expect("the image");
    let inst = temen_run::instantiate(image).expect("instantiate the shell");
    let run = inst
        .run(temen_run::Backend::Jit, &temen_run::RunConfig::default())
        .expect("run");
    assert_eq!(
        String::from_utf8_lossy(&run.stdout),
        "1000\n41\n42\n42\n",
        "{:?}",
        run.outcome
    );
}

const SHELL_JACL: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/../../shell/shell.jacl");
const PROGRAMS: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/pipelines");

/// The scripted terminal for `shell.jacl`: each step's keys, typed once the terminal has been sent
/// the step's marker at least that many times, so the script follows the shell rather than a clock.
const SHELL_SCRIPT: &[(&str, &str, usize)] = &[
    ("def x 41\r", "$ ", 1),
    ("proc sq {n} { * $n $n }\r", "\x1b[1mdef x 41", 1),
    ("sq [+ $x 1]\r", "\x1b[1mproc sq", 1),
    // Up, then Enter: the line before again.
    ("\x1b[A\r", "1764", 1),
    ("!gen hi | !upcase\r", "1764", 2),
    ("!nums 3 maps\r", "HI", 1),
    // A value of a schema: a reference, which the driver underlines.
    (
        "emit [map \"name\" \"notes.txt\"] [schema \"link\"]\r",
        "\x1b[1m!nums 3 maps",
        1,
    ),
    // Keys typed while the shell waits for a job are its input; those it leaves come back to the
    // prompt once it ends, and are erased there.
    (
        "sleep 1; concat \"in \" [to-string [length [deref $ctx->in]]]\rab",
        "\x1b[4mnotes.txt",
        1,
    ),
    // A job in the background, listed, then ended.
    ("\x7f\x7f!forever | !sink &\rjobs\r", "$ ab", 1),
    ("kill\r", "running", 1),
    // A job waited for, stopped at once (Ctrl-Z) and listed; another stopped, then resumed in the
    // background (`bg`), where it finishes, its output in its block; then the first waited for
    // again (`fg 10`) and ended (Ctrl-C). A Ctrl key is typed only while no job is waited for, so
    // it acts on the job its own line started.
    ("!forever | !upcase\r\x1ajobs\r", "cancelled", 1),
    (
        "sleep 2; print [concat \"wo\" \"ke\"]\r\x1ajobs\r",
        "stopped  !forever | !upcase",
        1,
    ),
    ("bg\rjobs\r", "stopped  sleep 2", 1),
    ("fg 10\r\x03", "woke", 1),
    ("nope\r", "cancelled", 2),
    // #218: lines that loop without reaching a job-control point of their own (an await, a sleep, a
    // pipeline's read) act on Ctrl-C and Ctrl-Z at their loops' headers. The keys typed after a
    // Ctrl key are the job's input until it ends, then come back to the prompt: the first line,
    // ended by Ctrl-C, starts the second, which Ctrl-Z stops; it is waited for again (`fg`) and
    // Ctrl-C ends it.
    (
        "print [concat \"spin\" \"ning\"]; while $true {}\r",
        "unsupported command head",
        1,
    ),
    (
        "\x03print [concat \"loop\" \"ing\"]; while $true {}\r",
        "spinning",
        1,
    ),
    ("\x1ajobs\r", "looping", 1),
    (
        "fg\r\x03quit\r",
        "stopped  print [concat \"loop\" \"ing\"]",
        1,
    ),
];

fn is_jacl_error(v: i64) -> bool {
    (v as u64) & (1u64 << 61) != 0
}

#[test]
fn the_shell_runs_each_line_in_its_own_domain() {
    // #204: a REPL in a terminal pane. Each line is a job: compiled in the shell and run in its
    // domain, on the Jit capability unir's store vat passes it, as a task whose output goes to its
    // blocks of the transcript. A line sees what the lines before it defined; programs run as jobs,
    // their typed output shown as values; and jobs run in the background, stop, resume and end.
    let programs = ["gen", "upcase", "nums", "forever", "sink"]
        .into_iter()
        .map(|name| {
            let path = format!("{PROGRAMS}/{name}.jacl");
            let (image, _) = jacl_runtime_harness::child_image(Path::new(&path))
                .unwrap_or_else(|e| panic!("{path}: {e}"));
            (name, image)
        })
        .collect();
    shell_sessions(programs, SHELL_SCRIPT, check_shell_session);
}

/// Runs `script` against `shell.jacl` in a pane on every engine, the shell granted `programs` as
/// `bin.NAME`, and checks each engine's output with `check`. Each engine runs on a thread of its
/// own, so one's failure is reported and the rest still run.
fn shell_sessions(
    programs: Vec<(&'static str, temen_ir::Module)>,
    script: &'static [(&'static str, &'static str, usize)],
    check: fn(temen_run::Backend, &str),
) {
    let (client, log2) =
        jacl_runtime_harness::repl::shell_image(Path::new(SHELL_JACL), true).expect("the image");
    let programs = std::sync::Arc::new(programs);
    let mut failed = Vec::new();
    for backend in [
        temen_run::Backend::Bytecode,
        temen_run::Backend::Jit,
    ] {
        let (client, programs) = (client.clone(), std::sync::Arc::clone(&programs));
        let session = move || {
            let out = shell_session(&client, log2, &programs, backend, script);
            check(backend, &out);
        };
        if std::thread::spawn(session).join().is_err() {
            failed.push(backend);
        }
    }
    assert!(failed.is_empty(), "failed on {failed:?}");
}

/// One session of `shell.jacl` in a pane on `backend`, its terminal typing `script`: each step's
/// keys, typed once the terminal has been sent the step's marker at least that many times. Its
/// output, once the terminal, the viewer, the view and the shell all ended well.
fn shell_session(
    client: &temen_ir::Module,
    log2: u8,
    programs: &[(&'static str, temen_ir::Module)],
    backend: temen_run::Backend,
    script: &'static [(&'static str, &'static str, usize)],
) -> String {
    use jacl_runtime_harness::pane;
    use std::sync::atomic::{AtomicU64, Ordering};
    use std::sync::{Arc, Mutex};
    static SEQ: AtomicU64 = AtomicU64::new(0);
    let seq = SEQ.fetch_add(1, Ordering::Relaxed);
    let dir = std::env::temp_dir()
        .join(format!("jacl_shell_{}_{seq}_{backend:?}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).expect("a scratch directory");
    let shown = Arc::new(Mutex::new(String::new()));
    let (tee, keys) = (Arc::clone(&shown), Arc::clone(&shown));
    let (client, dir2, programs) = (client.clone(), dir.clone(), programs.to_vec());
    let (done, finished) = std::sync::mpsc::channel();
    // The terminal vat waits on stdin's bell (theSherwood/unir#259). What the terminal shows
    // releases the script's next keys, so the tee rings it.
    let bell: Arc<jacl_runtime_harness::bell::Bell> = Arc::default();
    let waited = Arc::clone(&bell);
    std::thread::spawn(move || {
        let mut step = 0;
        let mut terminal = |cfg: &mut temen_run::RunConfig| {
            let (tee, rung) = (Arc::clone(&tee), Arc::clone(&bell));
            cfg.stdout_tee = Some(jacl_runtime_harness::stdout_tee(move |b| {
                tee.lock().unwrap().push_str(&String::from_utf8_lossy(b));
                jacl_runtime_harness::bell::ring(&rung);
            }));
            let keys = Arc::clone(&keys);
            cfg.stdin_source = Some(temen_run::StdinSource::new(move || {
                let (typed, marker, times) = *script.get(step)?;
                if keys.lock().unwrap().matches(marker).count() < times {
                    return None;
                }
                step += 1;
                Some(typed.as_bytes().to_vec())
            }));
        };
        let size = pane::Size { rows: 24, cols: 80 };
        let out = pane::run(
            &client,
            log2,
            &programs,
            backend,
            &dir2,
            size,
            &bell,
            &mut terminal,
        );
        let _ = done.send(out);
    });
    let out = finished
        .recv_timeout(std::time::Duration::from_secs(900))
        .unwrap_or_else(|_| {
            panic!(
                "{backend:?}: the shell never finished; it showed {:?}",
                shown.lock().unwrap()
            )
        });
    let _ = std::fs::remove_dir_all(&dir);
    assert!(
        jacl_runtime_harness::bell::waited(&waited),
        "{backend:?}: the terminal vat polled stdin instead of waiting on its bell"
    );
    println!("{backend:?}: {out:?}");
    let status = jacl_runtime_harness::pane::report(&out)
        .unwrap_or_else(|| panic!("{backend:?}: no report in {out:?}"));
    assert_eq!(
        status[..3],
        [0, 0, 0],
        "{backend:?}: the terminal, the viewer or the view failed: {out:?}"
    );
    assert!(
        !is_jacl_error(status[3]) && status[3] != -1,
        "{backend:?}: shell.jacl failed: {out:?}"
    );
    out
}

/// `the_shell_runs_each_line_in_its_own_domain`'s checks of a session's output.
fn check_shell_session(backend: temen_run::Backend, out: &str) {
    let at = |s: &str| {
        out.find(s)
            .unwrap_or_else(|| panic!("{backend:?}: no {s:?} in {out:?}"))
    };
    // Each line a block headed by the line in bold, holding its value.
    assert!(
        at("\x1b[1mdef x 41\x1b[0m") < at("\x1b[1msq [+ $x 1]\x1b[0m"),
        "{backend:?}"
    );
    // A line sees the binding and the proc the lines before it defined.
    assert!(at("\x1b[1msq [+ $x 1]\x1b[0m") < at("1764"), "{backend:?}");
    // A line that fails to compile shows why.
    assert!(
        at("\x1b[1mnope\x1b[0m") < at("unsupported command head"),
        "{backend:?}"
    );
    // A value emitted under a schema is a block of it: a reference, underlined.
    assert!(
        at("\x1b[1memit [map") < at("\x1b[4mnotes.txt\x1b[0m"),
        "{backend:?}"
    );
    // A job's input is the keys typed while the shell waits for it; it left them, so they came
    // back to the prompt.
    assert!(
        at("\x1b[1msleep 1; concat") < at("in 2") && at("in 2") < at("$ ab"),
        "{backend:?}"
    );
    // A pipeline's text is its job's output block; a program's values are a block of values.
    // `!gen hi | !upcase` prints `HI` 50 times, so when the viewer coalesces frames (common on
    // `Backend::Bytecode`) its bold header can scroll past the 24-row viewport before an
    // intermediate frame draws it (same as `!gen hello_bin` below, jacl_impl#328). Verify `HI`
    // appeared between the preceding line (`1764`) and the following line (`!nums 3 maps`), and
    // assert header order whenever an intermediate frame drew it.
    assert!(
        at("1764") < at("HI") && at("HI") < at("\x1b[1m!nums 3 maps"),
        "{backend:?}"
    );
    if let Some(hdr) = out.find("\x1b[1m!gen hi | !upcase") {
        assert!(hdr < at("HI"), "{backend:?}");
    }
    assert!(
        at("\x1b[1m!nums 3 maps") < at("value: I32(2)"),
        "{backend:?}"
    );
    // Whether a line's value block, its line in bold (followed by any right-aligned overlay on
    // the same header row) with the value on the next row, holds the `cancelled` error.
    let cancelled = |line: &str| {
        let head = format!("\x1b[1m{line}\x1b[0m");
        out.match_indices(&head).any(|(i, _)| {
            out[i + head.len()..]
                .split_once("H\x1b[K")
                .is_some_and(|(hdr_tail, value)| {
                    // Must reach the next row's cursor positioning without passing an earlier
                    // row erase (`H\x1b[K` is split on the first occurrence).
                    hdr_tail.contains("\x1b[") && value.starts_with("error: cancelled")
                })
        })
    };
    // A job in the background is listed running and ends when killed; one stopped is listed
    // stopped, and ends when it is waited for again and Ctrl-C ends it.
    let (running, stopped) = (
        at("running  !forever | !sink"),
        at("stopped  !forever | !upcase"),
    );
    assert!(
        running < at("error: cancelled") && at("error: cancelled") < stopped,
        "{backend:?}"
    );
    assert!(cancelled("!forever | !upcase"), "{backend:?}");
    // One stopped and resumed in the background is listed stopped, then running, and finishes.
    assert!(
        at("stopped  sleep 2") < at("running  sleep 2") && at("running  sleep 2") < at("woke"),
        "{backend:?}"
    );
    // #218: each looping line ran, and Ctrl-C ended it. The second was listed stopped by Ctrl-Z
    // first.
    let spin = "print [concat \"spin\" \"ning\"]; while $true {}";
    let looping = "print [concat \"loop\" \"ing\"]; while $true {}";
    assert!(
        at("spinning") < at("looping") && cancelled(spin),
        "{backend:?}"
    );
    assert!(
        at("looping") < at(&format!("stopped  {looping}")) && cancelled(looping),
        "{backend:?}"
    );
}

const DRAWN_JACL: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/services/drawn.jacl");

/// The scripted terminal for a full-screen job: the shell runs `drawn.jacl` with `full-screen`, and
/// `q` is typed into the job's region once the region shows what the job read back from the store.
/// The job ends, the line prints, and the shell quits.
const FULL_SCREEN_SCRIPT: &[(&str, &str, usize)] = &[
    (
        "full-screen \"bin.drawn\" \"job/drawn\" 10000000000 1073741824; print [concat \"job \" \"done\"]\r",
        "$ ",
        1,
    ),
    ("q", "drawn by a job", 1),
    ("quit\r", "job done", 1),
];

#[test]
fn a_full_screen_job_draws_its_region_and_keeps_its_store() {
    // jacl_impl#295: `full-screen` runs a JACL program as the line's full-screen job, in a region
    // the shell's jobs session gives it, with a session with the store beside the region
    // (theSherwood/unir#374, unir#624), as an editor runs (theSherwood/nisaba#48). The job
    // commits a line through its session and reads it back, then draws what it read at the size
    // its region gave it (`region`, `region-next`, `region-present`), waiting in `job-wait`. A
    // key typed into the region ends it (`region-close`), and the line goes on.
    let (image, _) = jacl_runtime_harness::child_image(Path::new(DRAWN_JACL))
        .unwrap_or_else(|e| panic!("drawn.jacl: {e}"));
    shell_sessions(vec![("drawn", image)], FULL_SCREEN_SCRIPT, |backend, out| {
        // The region showed the bytes read back through the job's store session; and once the job
        // ended, its last frame was its block in the transcript, drawn there again.
        let shown = out.matches("drawn by a job").count();
        assert!(shown >= 2, "{backend:?}: the job's frame shown {shown} times: {out:?}");
        let done = out.find("job done").expect("the line went on");
        assert!(out.find("drawn by a job").is_some_and(|at| at < done), "{backend:?}: {out:?}");
    });
}

/// Scripted shell session for #246 (variadic procs defined and called at the REPL) and #284
/// (new named keys Insert and F5 sent to the shell without crashing `map-has`).
const VARIADIC_AND_KEYS_SCRIPT: &[(&str, &str, usize)] = &[
    // Send Insert (\x1b[2~) and F5 (\x1b[15~) at the prompt before typing a variadic proc.
    ("\x1b[2~\x1b[15~proc f {..xs} { $xs }\r", "$ ", 1),
    ("f 10 20 30\r", "\x1b[1mproc f", 1),
    ("proc g {a, ..rest} { + $a [length $rest] }\r", "30", 1),
    ("g 100 1 2 3\r", "\x1b[1mproc g", 1),
    ("quit\r", "103", 1),
];

#[test]
fn the_shell_defines_and_calls_variadic_procs_and_handles_new_keys() {
    shell_sessions(vec![], VARIADIC_AND_KEYS_SCRIPT, |backend, out| {
        assert!(
            out.contains("103"),
            "{backend:?}: variadic proc g result missing: {out:?}"
        );
    });
}

/// Scripted shell session for #231: mid-line cursor motion & editing (Left/Right/Home/End,
/// Ctrl-A/E/W/U/K, Alt-B/F, Backspace/Delete), multi-line continuation on open `{` and `"`, and
/// live syntax colour from JACL's lexer.
const LINE_EDITOR_SCRIPT: &[(&str, &str, usize)] = &[
    // Type `def x 19`, Left, Backspace, insert `2`, End -> `def x 29`
    ("def x 19\x1b[D\x7f2\x1b[F\r", "$ ", 1),
    // Type `junk + $x 99`, Ctrl-A (`\x01`), Alt-F (`\x1bf`), Ctrl-U (`\x15`) -> ` + $x 99`,
    // Ctrl-E (`\x05`), Ctrl-W (`\x17`) -> ` + $x `, type `13` + `ZZZ`, Left*3, Delete*3 -> ` + $x 13` = 42
    (
        "junk + $x 99\x01\x1bf\x15\x05\x1713ZZZ\x1b[D\x1b[D\x1b[D\x1b[3~\x1b[3~\x1b[3~\r",
        "\x1b[1mdef x 29\x1b[0m",
        1,
    ),
    // Type `bad` then Alt-B, Ctrl-K (`\x0b`) clears to end; type multi-line proc across open `{`
    ("bad\x1bb\x0bproc dbl {n} {\r", "42", 1),
    // Continue on `.. ` prompt: `* $n 2` + Enter (still open `{`) + `}` + Enter (closes `{` & runs)
    ("* $n 2\r}\r", ".. ", 1),
    // Call the multi-line proc
    ("dbl 21\r", "\x1b[1mproc dbl", 1),
    // Multi-line string continuation across open `"`
    ("concat \"hi\r", "42", 2),
    ("there\" \"!\"\r", ".. ", 2),
    // Type without Enter first so the renderer draws syntax-highlighted prompt tokens
    ("def y 7", "there!", 1),
    ("\r", "\x1b[33m7\x1b[0m", 1),
    ("quit\r", "I32(7)", 1),
];

#[test]
fn the_shell_edits_lines_continues_multiline_and_highlights_syntax() {
    shell_sessions(vec![], LINE_EDITOR_SCRIPT, |backend, out| {
        // Mid-line edit produced `def x 29`, then ` + $x 13` -> 42.
        assert!(
            out.contains("\x1b[1mdef x 29\x1b[0m"),
            "{backend:?}: mid-line edited def x 29 missing: {out:?}"
        );
        assert!(
            out.matches("42").count() >= 2,
            "{backend:?}: expected 42 from mid-line edit and multi-line proc: {out:?}"
        );
        // Multi-line continuation prompt appeared and multi-line proc ran whole.
        assert!(
            out.contains(".. "),
            "{backend:?}: multi-line continuation prompt missing: {out:?}"
        );
        assert!(
            out.contains("there!"),
            "{backend:?}: multi-line string result missing: {out:?}"
        );
        // Syntax colour SGR sequences from JACL's lexer appeared: bold magenta keyword `def`,
        // yellow number `7`, and blue command head `concat`.
        assert!(
            out.contains("\x1b[1m\x1b[35mdef\x1b[0m") && out.contains("\x1b[33m7\x1b[0m"),
            "{backend:?}: lexer syntax colour ANSI escapes missing: {out:?}"
        );
    });
}

/// Scripted shell session for #232: completion from compiled environment (proc/var/struct/field)
/// and `bin.*` via ghost text / Tab acceptance, plus right-aligned block overlays showing exit
/// status, duration, and value type.
const COMPLETION_AND_OVERLAYS_SCRIPT: &[(&str, &str, usize)] = &[
    ("proc triple_val {n} { * $n 3 }\r", "$ ", 1),
    // Type prefix `trip`, wait for dim ghost text `\x1b[2mle_val`, press Tab, then ` 14` + Enter -> 42.
    ("trip", "\x1b[1mproc triple_val", 1),
    ("\t 14\r", "\x1b[2mle_val", 1),
    // Complete a granted `bin.*` capability (`!gen`) via Tab.
    ("!ge", "I32(42)", 1),
    ("\t hello_bin\r", "\x1b[2mn\x1b[0m", 1),
    // Also trigger an error block to verify error overlay.
    ("no_such_cmd\r", "hello_bin", 2),
    ("quit\r", "error:", 1),
];

#[test]
fn the_shell_completes_from_env_and_bins_and_shows_block_overlays() {
    let gen = jacl_runtime_harness::child_image(Path::new(concat!(
        env!("CARGO_MANIFEST_DIR"),
        "/tests/pipelines/gen.jacl"
    )))
    .expect("compile gen.jacl")
    .0;
    shell_sessions(
        vec![("gen", gen)],
        COMPLETION_AND_OVERLAYS_SCRIPT,
        |backend, out| {
            // Prefix `trip` completed via Tab to `triple_val 14` -> 42.
            assert!(
                out.contains("\x1b[1mtriple_val 14\x1b[0m") && out.contains("42"),
                "{backend:?}: Tab completion of defined proc failed: {out:?}"
            );
            // Prefix `!ge` offered dim ghost text `n` and completed via Tab to `!gen hello_bin`
            // (which prints `hello_bin` 50 times, scrolling its header past the 24-row screen).
            assert!(
                out.contains("\x1b[34m!\x1b[0mge\x1b[2mn\x1b[0m") && out.contains("hello_bin"),
                "{backend:?}: Tab completion of bin.gen failed: {out:?}"
            );
            // Block overlays show exit status, duration, and value type.
            assert!(
                out.contains("ok ") && out.contains("i32"),
                "{backend:?}: ok + duration + i32 type overlay missing: {out:?}"
            );
            assert!(
                out.contains("err "),
                "{backend:?}: err overlay missing: {out:?}"
            );
        },
    );
}

#[test]
fn repl_eval_scales_past_1024_globals_and_32_structs() {
    // jacl_impl#260 acceptance 1: 10,000 lines defining 5,000 globals and 100 structs, and every
    // later line sees them all (no silent drop past old fixed limits).
    let path = concat!(
        env!("CARGO_MANIFEST_DIR"),
        "/tests/services/repl_scale.jacl"
    );
    let (image, _) =
        jacl_runtime_harness::repl::shell_image(Path::new(path), false).expect("the image");
    let inst = temen_run::instantiate(image).expect("instantiate");
    let run = inst
        .run(temen_run::Backend::Jit, &temen_run::RunConfig::default())
        .expect("run");
    assert_eq!(
        String::from_utf8_lossy(&run.stdout),
        "4900\n8523\n2121\n",
        "{:?}",
        run.outcome
    );
}

#[test]
fn repl_eval_reclaims_jit_code_across_100000_lines() {
    // jacl_impl#260 acceptance 2: 100,000 one-line commands that leave nothing behind keep JIT
    // code within a fixed bound (`max_units = 256`, `max_bytes = 4 MiB`), succeeding only because
    // guest-driven `__vm_jit_compact` reclaims dead units between lines.
    let path = concat!(
        env!("CARGO_MANIFEST_DIR"),
        "/tests/services/repl_compact.jacl"
    );
    let (image, _) =
        jacl_runtime_harness::repl::shell_image(Path::new(path), false).expect("the image");
    let image_arc = std::sync::Arc::new(image.clone());
    let caps = [(
        "jit",
        temen_run::HostCap::jit(image_arc, 10, 256, 4 * 1024 * 1024),
    )];
    let inst = temen_run::instantiate(image).expect("instantiate");
    let run = inst
        .run_with_caps(
            temen_run::Backend::Jit,
            &temen_run::RunConfig::default(),
            &caps,
        )
        .expect("run");
    assert_eq!(
        String::from_utf8_lossy(&run.stdout),
        "100000\n",
        "{:?}",
        run.outcome
    );
}

const TUI_WIDGETS_JACL: &str = concat!(
    env!("CARGO_MANIFEST_DIR"),
    "/tests/services/tui_widgets.jacl"
);

/// Scripted terminal for jacl_impl#233: runs `tui_widgets.jacl` as a full-screen job in the
/// session's grid block, navigates list -> table -> input -> button with Tab and typing, and
/// confirms the rendered frame becomes the job's transcript block.
const TUI_WIDGETS_SCRIPT: &[(&str, &str, usize)] = &[
    (
        "full-screen \"bin.tui_widgets\" \"\" 10000000000 1073741824; print [concat \"tui \" \"done\"]\r",
        "$ ",
        1,
    ),
    // Wait for list + table + button to render, then Down in list, Tab to table, Tab to input,
    // type "hi", then wait for "hi" to appear and press Tab + Enter to activate [Send].
    ("\x1b[B\t\thi", "TUI Demo", 1),
    ("\t\r", "hi", 1),
    ("quit\r", "tui done", 1),
];

#[test]
fn a_tui_program_draws_list_table_and_input_in_a_grid_block() {
    // jacl_impl#233 acceptance 1: a JACL program draws a list, a table, an input, and a button in
    // a session's grid block on all available TEMEN engines (Bytecode and Jit).
    let (image, _) = jacl_runtime_harness::child_image(Path::new(TUI_WIDGETS_JACL))
        .unwrap_or_else(|e| panic!("tui_widgets.jacl: {e}"));
    shell_sessions(
        vec![("tui_widgets", image)],
        TUI_WIDGETS_SCRIPT,
        |backend, out| {
            for want in ["TUI Demo", "alpha", "Name", "alice", "hi", "[Send]", "tui done"] {
                assert!(
                    out.contains(want),
                    "{backend:?}: missing {want:?} in TUI output: {out:?}"
                );
            }
            // Its last frame becomes the job's grid block in the transcript (shown >= 2 times).
            let shown = out.matches("TUI Demo").count();
            assert!(
                shown >= 2,
                "{backend:?}: TUI frame shown {shown} times (expected live + block): {out:?}"
            );
        },
    );
}

#[test]
fn a_runtime_built_without_unir_has_no_tui_builtins() {
    // jacl_impl#233 acceptance 2: the TUI builtins belong to JACL's unir layer; the core runtime
    // built without `-DJACL_UNIR` exports none of them and refuses linking a TUI program.
    let core = jacl_runtime_harness::translate_runtime_core();
    let leaked: Vec<&str> = core
        .exports
        .iter()
        .map(|(name, _)| name.as_str())
        .filter(|name| name.starts_with("jacl_tui_"))
        .collect();
    assert!(
        leaked.is_empty(),
        "non-unir runtime must not export TUI builtins: {leaked:?}"
    );
    let prog =
        jacl_runtime_harness::emit_program(Path::new(TUI_WIDGETS_JACL)).expect("emit tui_widgets");
    let link_res = temen_ir::link(&[
        temen_ir::LinkUnit {
            module: prog,
            exports: Vec::new(),
            data_exports: Vec::new(),
        },
        temen_ir::LinkUnit {
            module: core.module,
            exports: core.exports,
            data_exports: Vec::new(),
        },
    ]);
    assert!(
        link_res.is_err(),
        "linking a TUI program against the non-unir runtime must fail"
    );
}

const TUI_PASSWORD_JACL: &str = concat!(
    env!("CARGO_MANIFEST_DIR"),
    "/tests/services/tui_password.jacl"
);

#[test]
fn shell_redacts_secret_values_and_tui_password_masks_input() {
    // jacl_impl#124:
    // 1. A secret value returned in the shell REPL redacts as `[secret]` in the transcript
    //    (its bytes are never persisted into the transcript value block).
    // 2. `tui-password` masks typed characters as `•` and never renders plaintext on screen.
    let (image, _) = jacl_runtime_harness::child_image(Path::new(TUI_PASSWORD_JACL))
        .unwrap_or_else(|e| panic!("tui_password.jacl: {e}"));
    const SCRIPT: &[(&str, &str, usize)] = &[
        ("def tok [set-secret [concat \"sec\" \"ret99\"]]; $tok\r", "$ ", 1),
        (
            "full-screen \"bin.tui_password\" \"\" 10000000000 1073741824; print [concat \"pw-\" \"done\"]\r",
            "[secret]",
            1,
        ),
        // Type "xyz" into focused password input once PW-BOX mounts; wait for 3 bullets, then Enter.
        ("xyz", "PW-BOX", 1),
        ("\r", "\u{2022}\u{2022}\u{2022}", 1),
        ("quit\r", "pw-done", 1),
    ];
    shell_sessions(vec![("tui_password", image)], SCRIPT, |backend, out| {
        assert!(
            out.contains("[secret]"),
            "{backend:?}: missing [secret] in shell output: {out:?}"
        );
        assert!(
            !out.contains("secret99"),
            "{backend:?}: secret value leaked into shell transcript: {out:?}"
        );
        assert!(
            out.contains("\u{2022}\u{2022}\u{2022}"),
            "{backend:?}: missing masked bullets from tui-password: {out:?}"
        );
        assert!(
            !out.contains("xyz"),
            "{backend:?}: tui-password leaked plaintext 'xyz' on screen: {out:?}"
        );
        assert!(
            out.contains("pw-done"),
            "{backend:?}: missing pw-done: {out:?}"
        );
    });
}

#[test]
fn shell_read_secret_and_live_vault_round_trip() {
    // jacl_impl#325 + unir#719:
    // 1. Interactive `read-secret` switches the pane into volatile RAM-only prompt mode (`prompt`
    //    substream), renders masked bullets without touching `~shell/line` or history, and returns
    //    a `JACL_FLAG_SECRET` value with provenance `"prompt"`.
    // 2. Live `$ctx->vault` (`vault-put`, `vault-list`, `vault-get`, `vault-delete`) round-trips
    //    the secret over the compartment-bound `sec/vault` vat (`Type::Secret(Bytes)`), preserves
    //    `JACL_FLAG_SECRET` on read-back, redacts as `[secret]` in transcript, and never leaks
    //    plaintext bytes anywhere in terminal output.
    const SCRIPT: &[(&str, &str, usize)] = &[
        // 1. Prompt for a secret and keep it in `$e` (returns `[secret]` to transcript).
        // Build "Token: " via concat so the script matches the rendered volatile prompt, not the
        // echoed command line.
        ("def e [read-secret [concat \"Tok\" \"en: \"]]; $e\r", "$ ", 1),
        // Type "z9q7x" into the volatile secret prompt once "Token: " renders, then press Enter.
        ("z9q7x", "Token: ", 1),
        ("\r", "\u{2022}\u{2022}\u{2022}\u{2022}\u{2022}", 1),
        // 2. Verify prompt provenance and store in live `sec/vault` vat.
        (
            "assert [== [secret-origin $e] \"prompt\"]; vault-put \"api/k\" $e\r",
            "Text([secret])",
            1,
        ),
        // 3. List + fetch back from vault; verify secret flag, `"vault"` provenance, equality,
        //    and transcript redaction (`Text([secret])`).
        (
            "assert [== [index [vault-list \"api/\"] 0] \"api/k\"]; def g [vault-get \"api/k\"]; $g\r",
            "Text(ok)",
            1,
        ),
        (
            "assert [== [secret-origin $g] \"vault\"]; assert [== [clear-secret $g] [clear-secret $e]]; vault-delete \"api/k\"\r",
            "Text([secret])",
            2,
        ),
        // 4. Confirm deletion returns an error on subsequent `vault-get`.
        (
            "assert [error? [vault-get \"api/k\"]]; print [concat \"v\" \"ok\"]\r",
            "Text(ok)",
            2,
        ),
        ("quit\r", "vok", 1),
    ];
    shell_sessions(Vec::new(), SCRIPT, |backend, out| {
        assert!(
            out.contains("Token: "),
            "{backend:?}: missing volatile secret prompt label: {out:?}"
        );
        assert!(
            out.contains("\u{2022}\u{2022}\u{2022}\u{2022}\u{2022}"),
            "{backend:?}: missing 5 masked bullets from volatile prompt: {out:?}"
        );
        assert!(
            !out.contains("z9q7x"),
            "{backend:?}: volatile secret leaked into terminal/transcript: {out:?}"
        );
        assert!(
            out.matches("Text([secret])").count() >= 2,
            "{backend:?}: expected redacted [secret] for both read-secret and vault-get: {out:?}"
        );
        assert!(
            out.contains("vok"),
            "{backend:?}: live sec/vault round-trip did not complete: {out:?}"
        );
    });
}

#[test]
fn repl_eval_isolates_fuel_depth_and_oom_across_tasks() {
    // jacl_impl#216 + #217: per-line fuel exhaustion, REPL call-depth overflow, and allocation
    // exhaustion end only that line's task while sibling jobs and subsequent lines keep running.
    let path = concat!(
        env!("CARGO_MANIFEST_DIR"),
        "/tests/services/repl_isolation.jacl"
    );
    let (image, _) =
        jacl_runtime_harness::repl::shell_image(Path::new(path), false).expect("the image");
    for backend in [temen_run::Backend::Bytecode, temen_run::Backend::Jit] {
        let inst = temen_run::instantiate(image.clone()).expect("instantiate repl_isolation");
        let run = inst
            .run(backend, &temen_run::RunConfig::default())
            .expect("run");
        assert_eq!(
            String::from_utf8_lossy(&run.stdout),
            "isolation-ok\n",
            "{backend:?}: {:?}",
            run.outcome
        );
    }
}

#[test]
fn shell_isolates_line_fuel_depth_and_oom() {
    // jacl_impl#216 + #217: in live `shell.jacl`, a line that overflows call depth, exhausts its
    // fuel budget, or exceeds its allocation budget ends as its own error block while the shell
    // and its background jobs keep running (on both Bytecode and JIT).
    let programs: Vec<(&'static str, temen_ir::Module)> = ["forever", "sink"]
        .into_iter()
        .map(|name| {
            let path = format!("{PROGRAMS}/{name}.jacl");
            (
                name,
                jacl_runtime_harness::child_image(Path::new(&path))
                    .unwrap_or_else(|e| panic!("{name}: {e}"))
                    .0,
            )
        })
        .collect();
    const SCRIPT: &[(&str, &str, usize)] = &[
        ("!forever | !sink &\rjobs\r", "$ ", 1),
        ("proc b {n} { + 1 [b [+ $n 1]] }; b 0\r", "running  !forever | !sink", 1),
        ("set-line-fuel 2000; print [concat \"f\" \"ok\"]\r", "error: call depth exceeded", 1),
        ("while $true {}\r", "fok", 1),
        ("set-line-fuel -1; set-line-mem 131072; print [concat \"m\" \"ok\"]\r", "error: fuel exhausted", 1),
        (
            "mut v [vec]; while $true { set v [vec-push $v \"0123456789abcdef\"] }\r",
            "mok",
            1,
        ),
        ("set-line-mem -1; + 40 2\r", "error: out of memory", 1),
        ("jobs\r", "42", 1),
        ("quit\r", "running  !forever | !sink", 2),
    ];
    shell_sessions(programs, SCRIPT, |backend, out| {
        assert!(
            out.contains("error: call depth exceeded"),
            "{backend:?}: missing call depth error: {out:?}"
        );
        assert!(
            out.contains("error: fuel exhausted"),
            "{backend:?}: missing fuel exhausted error: {out:?}"
        );
        assert!(
            out.contains("error: out of memory"),
            "{backend:?}: missing out of memory error: {out:?}"
        );
        assert!(
            out.contains("42"),
            "{backend:?}: shell did not survive after isolated errors: {out:?}"
        );
        assert!(
            out.matches("running  !forever | !sink").count() >= 2,
            "{backend:?}: background job did not survive isolated line errors: {out:?}"
        );
    });
}

#[test]
fn repl_enforces_typer_with_persistent_ctx() {
    // #335: repl-eval seeds persistent `ctx` declarations and live `$ctx` keys into `typer_infer`
    // and rejects type errors (e.g., implicit boxing, type mismatches) instead of ignoring them.
    let dir = std::env::temp_dir().join(format!("jacl_repl_typer_{}", std::process::id()));
    std::fs::create_dir_all(&dir).expect("temp dir");
    let prog = dir.join("repl_typer.jacl");
    std::fs::write(
        &prog,
        r#"
ctx mut str custom_slot "hello"
proc main {} {
  # Live `$ctx` field installed via with-ctx is visible to typer_infer.
  with-ctx {custom_slot "from-ctx"} {
    print [repl-eval "\$ctx->custom_slot"]
  }
  # Persistent `ctx` declaration across lines.
  print [repl-eval "ctx mut i32 repl_n 10"]
  print [repl-eval "\$ctx->repl_n"]
  # Implicit boxing of a typed local into a dyn vec is rejected at compile time (#281/#335).
  def e1 [repl-eval "def i64 x 5; vec \$x"]
  print [error? $e1]
  print [starts-with? [error-val $e1] "type error: "]
  # Type mismatch on typed binding is rejected at compile time.
  def e2 [repl-eval "def i32 bad \"oops\""]
  print [error? $e2]
  print [starts-with? [error-val $e2] "type error: "]
  # Explicit boxing succeeds cleanly.
  print [repl-eval "def i64 x 5; def v [vec [box \$x]]; deref [vec-get \$v 0]"]
  0
}
main
"#,
    )
    .expect("write repl_typer.jacl");

    let (image, _) = jacl_runtime_harness::repl::shell_image(&prog, false).expect("shell image");
    let _ = std::fs::remove_dir_all(&dir);
    for backend in [temen_run::Backend::Bytecode, temen_run::Backend::Jit] {
        let inst = temen_run::instantiate(image.clone()).expect("instantiate");
        let run = inst
            .run(backend, &temen_run::RunConfig::default())
            .expect("run");
        assert_eq!(
            String::from_utf8_lossy(&run.stdout),
            "from-ctx\n10\n10\ntrue\ntrue\ntrue\ntrue\n5\n",
            "{backend:?}: {:?}",
            run.outcome
        );
    }
}

#[test]
fn repl_calls_application_functions_link_and_runtime() {
    // #291: a REPL line can call application functions registered either at link time
    // (`shell_image_with_app` extra_exports) or at runtime (`jacl_repl_register`), while
    // unregistered application functions remain unreachable to `repl-eval`.
    let dir = std::env::temp_dir().join(format!("jacl_repl_app_{}", std::process::id()));
    std::fs::create_dir_all(&dir).expect("temp dir");
    let app_c = dir.join("app_funcs.c");
    let app_ll = dir.join("app_funcs.ll");
    let prog = dir.join("repl_app.jacl");

    std::fs::write(
        &app_c,
        r#"
#include <stdint.h>
extern void jacl_repl_register(const char *name, void (*fn)(void));
int64_t app_link_mul(int64_t a, int64_t b) { return a * b; }
int64_t app_rt_add(int64_t a, int64_t b) { return a + b; }
int64_t app_unlisted(int64_t a) { return a + 99; }
int64_t app_init_repl(void) {
  jacl_repl_register("app_rt_add", (void (*)(void))app_rt_add);
  return 0;
}
"#,
    )
    .expect("write app_funcs.c");

    let st = std::process::Command::new("clang")
        .args([
            "-O2",
            "-S",
            "-emit-llvm",
            "-fno-vectorize",
            "-fno-slp-vectorize",
            "-w",
            "--target=x86_64-unknown-linux-gnu",
        ])
        .arg(&app_c)
        .arg("-o")
        .arg(&app_ll)
        .status()
        .expect("clang app_funcs.c");
    assert!(st.success(), "clang failed on app_funcs.c");
    let app_t = jacl_runtime_harness::translate_unit(&app_ll);
    let app_unit = temen_ir::LinkUnit {
        module: app_t.module,
        exports: app_t.exports,
        ..Default::default()
    };

    std::fs::write(
        &prog,
        r#"
extern app_init_repl {} i64
proc main {} {
  app_init_repl
  # Link-time registered export, persisted across separate extern + call lines.
  print [repl-eval "extern app_link_mul {i64 a, i64 b} i64"]
  print [repl-eval "app_link_mul 6 7"]
  # Runtime-registered export via jacl_repl_register.
  print [repl-eval "extern app_rt_add {i64 a, i64 b} i64; app_rt_add 19 23"]
  # Unregistered export must be refused (allowlist enforcement).
  print [error? [repl-eval "extern app_unlisted {i64 a} i64; app_unlisted 1"]]
  0
}
main
"#,
    )
    .expect("write repl_app.jacl");

    let (image, _) = jacl_runtime_harness::repl::shell_image_with_app(
        &prog,
        vec![app_unit],
        &["app_link_mul"],
        false,
    )
    .expect("shell_image_with_app");
    let _ = std::fs::remove_dir_all(&dir);

    for backend in [temen_run::Backend::Bytecode, temen_run::Backend::Jit] {
        let inst = temen_run::instantiate(image.clone()).expect("instantiate");
        let run = inst
            .run(backend, &temen_run::RunConfig::default())
            .expect("run");
        assert_eq!(
            String::from_utf8_lossy(&run.stdout),
            "nil\n42\n42\ntrue\n",
            "{backend:?}: {:?}",
            run.outcome
        );
    }
}

#[test]
fn repl_analyze_caps_and_ungranted_ctx_warnings() {
    // #373: `[analyze-caps SRC]` returns a JSON footprint (and rejects fail-closed `# caps:`
    // violations), while `[repl-analyze LINE]` warns on ungranted/nil `$$cap` references.
    let dir = std::env::temp_dir().join(format!("jacl_repl_caps_{}", std::process::id()));
    std::fs::create_dir_all(&dir).expect("temp dir");
    let prog = dir.join("repl_caps.jacl");
    std::fs::write(
        &prog,
        r##"
proc main {} {
  def pure_j [analyze-caps "def x [+ 1 2]"]
  print [starts-with? $pure_j "{\"pure\":true,"]

  def fs_j [analyze-caps "read-file \"/a\"; !grep x y"]
  print [error? $fs_j]
  print [!= [find $fs_j "\"fs\""] -1]
  print [!= [find $fs_j "\"bin:grep\""] -1]

  def bad [analyze-caps "# caps: [clock]\nread-file \"/a\""]
  print [error? $bad]
  print [starts-with? [error-val $bad] "caps error:"]

  # `$$vault` is absent from $ctx -> warning; `$$clock` denied to $nil -> warning;
  # `$$clock` default host cap -> no warning.
  def a1 [repl-analyze "def v \$\$vault"]
  print [length [map-get $a1 "warnings"]]
  def a2 [with-ctx {clock $nil} { repl-analyze "def c \$\$clock" }]
  print [length [map-get $a2 "warnings"]]
  def a3 [repl-analyze "def c \$\$clock"]
  print [length [map-get $a3 "warnings"]]
  0
}
main
"##,
    )
    .expect("write repl_caps.jacl");

    let (image, _) = jacl_runtime_harness::repl::shell_image(&prog, false).expect("shell image");
    let _ = std::fs::remove_dir_all(&dir);
    for backend in [temen_run::Backend::Bytecode, temen_run::Backend::Jit] {
        let inst = temen_run::instantiate(image.clone()).expect("instantiate");
        let run = inst
            .run(backend, &temen_run::RunConfig::default())
            .expect("run");
        assert_eq!(
            String::from_utf8_lossy(&run.stdout),
            "true\nfalse\ntrue\ntrue\ntrue\ntrue\n1\n1\n0\n",
            "{backend:?}: {:?}",
            run.outcome
        );
    }
}

#[test]
fn repl_schema_and_match_persist_across_lines() {
    let dir = std::env::temp_dir().join(format!("jacl_repl_schema_{}", std::process::id()));
    let _ = std::fs::create_dir_all(&dir);
    let prog = dir.join("repl_schema.jacl");
    std::fs::write(
        &prog,
        r##"
proc main {} {
  def r1 [repl-eval "schema Pt {i32 x, i32 y}"]
  print [error? $r1]
  def r2 [repl-eval "def p [Pt x 7 y 11]; + \$p->x \$p->y"]
  print $r2
  def r3 [repl-eval "schema Reply [sum {Ok, Error text}]"]
  print [error? $r3]
  def r4 [repl-eval "match Reply [map \"Error\" \"boom\"] { Ok { \"ok\" }; Error e { \$e } }"]
  print $r4
  # Non-exhaustive schema-checked match in REPL is caught by the typer.
  def r5 [repl-eval "match Reply \"Ok\" { Ok { \"ok\" } }"]
  print [error? $r5]
  0
}
main
"##,
    )
    .expect("write repl_schema.jacl");

    let (image, _) = jacl_runtime_harness::repl::shell_image(&prog, false).expect("shell image");
    let _ = std::fs::remove_dir_all(&dir);
    for backend in [temen_run::Backend::Bytecode, temen_run::Backend::Jit] {
        let inst = temen_run::instantiate(image.clone()).expect("instantiate");
        let run = inst
            .run(backend, &temen_run::RunConfig::default())
            .expect("run");
        assert_eq!(
            String::from_utf8_lossy(&run.stdout),
            "false\n18\nfalse\nboom\ntrue\n",
            "{backend:?}: {:?}",
            run.outcome
        );
    }
}

#[test]
fn the_shell_exposes_first_class_caps_and_schema_info() {
    // #370: live Unir session verifies JACL_TAG_CAP handles for $$store / [schema "link"],
    // fail-closed rejection of raw integer handles, [schema-info] reflection via unir#798,
    // and mock closure dispatch through with-ctx + $$store.
    const CAP_SCRIPT: &[(&str, &str, usize)] = &[
        (
            "concat [to-string [cap? $$store]] \"|\" [typeof $$store] \"|\" [to-string $$store] \"|\" [cap-label $$store]\r",
            "$ ",
            1,
        ),
        (
            "def si [schema-info $$store]; concat \"subs=\" [to-string [length [map-get $si \"substreams\"]]] \"|types=\" [to-string [> [length [map-get $si \"types\"]] 0]]\r",
            "true|cap|#<service store>|store",
            1,
        ),
        (
            "def lk [schema \"link\"]; def li [schema-info $lk]; concat [to-string $lk] \"|\" [to-string [> [length [map-get $li \"types\"]] 0]]\r",
            "types=true",
            1,
        ),
        (
            "concat \"int_err=\" [to-string [error? [service-call 0 [map \"Head\" \"x\"]]]] \"|mock=\" [map-get [with-ctx {store [\\ map \"M\" $it]} { service-call $$store \"ok\" }] \"M\"]\r",
            "#<schema link>|true",
            1,
        ),
        ("quit\r", "int_err=true|mock=ok", 1),
    ];

    let (client, log2) =
        jacl_runtime_harness::repl::shell_image(Path::new(SHELL_JACL), true).expect("shell image");
    let out = shell_session(&client, log2, &[], temen_run::Backend::Jit, CAP_SCRIPT);
    assert!(out.contains("true|cap|#<service store>|store"), "{out}");
    assert!(out.contains("types=true"), "{out}");
    assert!(out.contains("#<schema link>|true"), "{out}");
    assert!(out.contains("int_err=true|mock=ok"), "{out}");
}

#[test]
fn the_shell_live_schema_completions_and_diagnostics() {
    // #372: live Unir shell verifies:
    //  1) `$$st` -> `$$store` completion,
    //  2) `[service-call $$store [map "H` -> `"Head"` live schema variant completion,
    //  3) `[service-send $$pane [map "p` -> `"prompt"` live pane substream completion,
    //  4) macro-free error-recovering `[repl-analyze]` catches arity/unknown-command/unknown-var
    //     without running user macros and survives deeply nested partial lines (64 KiB stack safe),
    //  5) live inline diagnostic overlay renders on `~shell/line` before pressing Enter.
    const SCRIPT: &[(&str, &str, usize)] = &[
        // Verify macro-free [repl-analyze] diagnostics and deep-nesting stack safety.
        // `boom` calls `syntax-error` if expanded; repl-analyze must not run it.
        (
            "defmacro boom {} { syntax-error \"macro ran\" }; def a1 [repl-analyze \"[length 1 2]\"]; def a2 [repl-analyze \"[boguscmd 1]\"]; def a3 [repl-analyze \"[boom]\"]; def deep [repl-analyze \"[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[\"]; print [concat \"d1=\" [map-get $a1 \"diag\"]]; print [concat \"d2=\" [map-get $a2 \"diag\"]]; print [concat \"d3=\" [map-get $a3 \"diag\"] \"|open=\" [to-string [map-get $deep \"open\"]]]\r",
            "$ ",
            1,
        ),
        // Type `$$st` -> ghost text offers `ore`, then Tab accepts `$$store`.
        ("$$st", "d3=|open=true", 1),
        ("\t", "\x1b[2more\x1b[0m", 1),
        // Clear line, type `[service-call $$store [map "H` -> live store schema offers `"Head"`.
        ("\x03[service-call $$store [map \"H", "$$store", 1),
        ("\t", "\x1b[2mead\"\x1b[0m", 1),
        // Clear line, type `[service-send $$pane [map "p` -> live pane schema offers `"prompt"`.
        ("\x03[service-send $$pane [map \"p", "\"Head\"", 1),
        ("\t", "\x1b[2mrompt\"\x1b[0m", 1),
        // Clear line, type an arity error without pressing Enter to observe the inline diagnostic overlay.
        ("\x03[cap? 1 2]", "\"prompt\"", 1),
        ("\x03quit\r", "cap?: expected at most 1", 1),
    ];

    let (client, log2) =
        jacl_runtime_harness::repl::shell_image(Path::new(SHELL_JACL), true).expect("shell image");
    let out = shell_session(&client, log2, &[], temen_run::Backend::Jit, SCRIPT);
    assert!(out.contains("d1=length: expected at most 1"), "{out}");
    assert!(out.contains("d2=unknown command: boguscmd"), "{out}");
    assert!(out.contains("d3=|open=true"), "repl-analyze must not execute user macros: {out}");
    assert!(out.contains("$$store"), "missing $$st -> $$store completion: {out}");
    assert!(!out.contains("ungranted $$store"), "granted $$store should not show ungranted warning: {out}");
    assert!(out.contains("\"Head\""), "missing live store schema completion: {out}");
    assert!(out.contains("\"prompt\""), "missing live pane schema completion: {out}");
    assert!(out.contains("cap?: expected at most 1"), "missing inline line diagnostic overlay: {out}");
}

#[test]
fn the_shell_runs_portable_closures_and_pinned_use() {
    // #374: live Unir shell verifies:
    //  1) `[portable {min_size} { > $it->size $min_size }]` round-trips cleanly across a real
    //     Unir value edge (transcript push),
    //  2) `[run-portable]` evaluates it in a zero-cap budgeted sandbox, rejects tampered impure
    //     bodies (`# caps: pure`), and enforces fuel limits,
    //  3) `use @alice/math#blake3:<hex> {add-ten}` via mock `$$resolver` fetches, verifies
    //     BLAKE3-256, JIT-evaluates the module into the live REPL, and makes `add-ten` callable.
    const SCRIPT: &[(&str, &str, usize)] = &[
        (
            "def min_size 100; def pred [portable {min_size} { > $it->size $min_size }]; print [concat \"r1=\" [to-string [run-portable $pred [map \"size\" 250]]] \"|r2=\" [to-string [run-portable $pred [map \"size\" 50]]]]\r",
            "$ ",
            1,
        ),
        // Push `$pred` across the live Unir transcript value edge (`value.usc`) and check evil/fuel rejection.
        (
            "$pred\r",
            "r1=true|r2=false",
            1,
        ),
        (
            "def evil [map \"__portable\" $true \"captures\" [map] \"body\" \"{ print \\\"boom\\\" }\"]; def spin [portable {} { while $true { 0 } }]; print [concat \"evil=\" [to-string [error? [run-portable $evil $nil]]] \"|fuel=\" [to-string [error? [run-portable $spin $nil 2000 0]]]]\r",
            "__portable",
            1,
        ),
        (
            "def msrc \"proc add-ten {x} { + \\x24x 10 }; add-ten 32\"; def mhex \"1cc017fab03be14ba340a608a87dd561dc252a1298db7d70af54e026c865b722\"; proc rmock {req} { if [map-has $req \"Resolve\"] { map \"Resolved\" [map \"digest\" $mhex] } else { map \"PinBytes\" $msrc } }; def res [with-ctx {resolver $rmock} { use @alice/math#blake3:1cc017fab03be14ba340a608a87dd561dc252a1298db7d70af54e026c865b722 {add-ten} }]; print [concat \"use=\" [to-string $res]]\r",
            "evil=true|fuel=true",
            1,
        ),
        (
            "print [concat \"call=\" [to-string [add-ten 90]]]\r",
            "use=42",
            1,
        ),
        ("quit\r", "call=100", 1),
    ];

    let (client, log2) =
        jacl_runtime_harness::repl::shell_image(Path::new(SHELL_JACL), true).expect("shell image");
    let out = shell_session(&client, log2, &[], temen_run::Backend::Jit, SCRIPT);
    assert!(out.contains("r1=true|r2=false"), "{out}");
    assert!(out.contains("__portable"), "portable map did not round-trip across transcript edge: {out}");
    assert!(out.contains("evil=true|fuel=true"), "{out}");
    assert!(out.contains("use=42"), "{out}");
    assert!(out.contains("call=100"), "{out}");
}

#[test]
fn repl_runs_portable_closures_and_pinned_use() {
    let path = concat!(
        env!("CARGO_MANIFEST_DIR"),
        "/tests/services/repl_portable.jacl"
    );
    let (image, _) =
        jacl_runtime_harness::repl::shell_image(Path::new(path), false).expect("repl image");
    let inst = temen_run::instantiate(image).expect("instantiate");
    let run = inst
        .run(temen_run::Backend::Jit, &temen_run::RunConfig::default())
        .expect("run");
    let out = String::from_utf8_lossy(&run.stdout);
    assert_eq!(
        out,
        "true\ntrue\nfalse\ntrue\ntrue\n42\n100\n",
        "outcome={:?}\nstdout={out}",
        run.outcome
    );
}

#[test]
fn repl_soft_errors_and_isolated_preserve_live_session() {
    // #375: assert $false, panic, and isolated {} fuel/mem exhaustion return catchable errors
    // while preserving live def/proc/closure bindings across lines.
    let path = concat!(
        env!("CARGO_MANIFEST_DIR"),
        "/tests/services/repl_soft_errors.jacl"
    );
    let (image, _) =
        jacl_runtime_harness::repl::shell_image(Path::new(path), false).expect("repl image");
    let inst = temen_run::instantiate(image).expect("instantiate");
    let run = inst
        .run(temen_run::Backend::Jit, &temen_run::RunConfig::default())
        .expect("run");
    let out = String::from_utf8_lossy(&run.stdout);
    assert_eq!(
        out,
        "42\ntrue\ntrue\n42\ntrue\ntrue\ntrue\n41|42|42\n",
        "outcome={:?}\nstdout={out}",
        run.outcome
    );
}

#[test]
fn repl_worker_entrypoint_compiles_clean_with_no_pane_cap() {
    // #375 / unir#800: verify shell/repl_worker.jacl compiles cleanly to a REPL shell image
    // and never opens raw `pane` control (SecretPrompt stays strictly in shell-ui).
    let worker_path = Path::new(concat!(
        env!("CARGO_MANIFEST_DIR"),
        "/../../shell/repl_worker.jacl"
    ));
    let src = std::fs::read_to_string(worker_path).expect("read repl_worker.jacl");
    assert!(
        !src.contains("service \"pane\""),
        "repl_worker.jacl must never open raw pane capability"
    );
    let (_image, log2) =
        jacl_runtime_harness::repl::shell_image(worker_path, true).expect("repl_worker image");
    assert!(log2 >= 22);
}

#[test]
fn the_shell_isolated_catches_hard_trap_in_child_vat() {
    // #375: in live Unir shell.jacl, `isolated { ... }` spawns a one-shot budgeted child vat:
    //  1) normal expression returns its value across the Unir child vat edge,
    //  2) a real Temen hard trap (`i64` div-by-zero) inside the child vat returns a catchable
    //     error value without crashing or restarting the parent shell,
    //  3) `assert $false` returns a catchable error while live bindings/procs survive intact.
    const SCRIPT: &[(&str, &str, usize)] = &[
        (
            "def keep 42; proc add1 {v} { + $v 1 }; def okv [isolated { + 20 22 }]; print [concat \"iso=\" [to-string $okv]]\r",
            "$ ",
            1,
        ),
        (
            "def tr [isolated { proc boom {i64 n} i64 { / 1 $n }; boom 0 }]; def ae [assert $false]; print [concat \"trap=\" [to-string [error? $tr]] \"|ae=\" [to-string [error? $ae]] \"|keep=\" [to-string $keep] \"|fn=\" [to-string [add1 99]]]\r",
            "iso=42",
            1,
        ),
        ("quit\r", "trap=true|ae=true|keep=42|fn=100", 1),
    ];

    let (client, log2) =
        jacl_runtime_harness::repl::shell_image(Path::new(SHELL_JACL), true).expect("shell image");
    let out = shell_session(&client, log2, &[], temen_run::Backend::Jit, SCRIPT);
    assert!(out.contains("iso=42"), "{out}");
    assert!(out.contains("trap=true|ae=true|keep=42|fn=100"), "{out}");
}










