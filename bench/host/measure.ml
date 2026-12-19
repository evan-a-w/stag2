open Core
module Driver = Stag_driver.Driver
module Runtime_eval = Stag_runtime_eval
module Core_ir = Stag_core_ir
module Source = Stag_jit.Program_source
module Expect = Stag_driver.Expect_test_runner

let checked = function
  | Ok driver -> driver
  | Error errors ->
    List.iter errors ~f:(fun e -> eprint_s (Driver.Error.sexp_of_t e));
    exit 1
;;

let corpus_reference files limits =
  let output = Buffer.create 256 in
  let driver =
    Driver.check_files
      ~interpreter:Stag_treewalk.interpreter
      ~limits
      ~output:(Buffer.add_string output)
      files
    |> checked
  in
  Buffer.clear output;
  Or_error.ok_exn (Driver.eval ~limits driver);
  let tests = Expect.tests driver in
  List.iter tests ~f:(fun test ->
    let recorder = Expect.Recorder.create () in
    let result =
      Expect.evaluate
        ~limits
        driver
        test
        ~output:(fun bytes ->
          Buffer.add_string output bytes;
          Expect.Recorder.output recorder bytes)
        ~expect:(Expect.Recorder.expect recorder)
    in
    let checked = Expect.Recorder.finish recorder test result in
    if not (Expect.Test_result.passed checked)
    then failwith (Sexp.to_string_hum (Expect.Test_result.sexp_of_t checked)));
  Out_channel.write_all "expected" ~data:(Buffer.contents output);
  printf "%d\n" (List.length tests)
;;

let needs_process (fn : Core_ir.Runtime_fn.t) =
  match fn with
  | Jit_run
  | Exit
  | Argv
  | Read_line
  | Read_all_stdin
  | Read_file
  | Write_file
  | File_exists
  | Remove_file
  | Rename_file
  | Mkdir
  | Readdir
  | Getenv
  | Test_init
  | Test_next_index
  | Test_marker
  | Test_marker_exn
  | Bench_next_session
  | Bench_next_run
  | Bench_ready
  | Bench_start
  | Bench_stop
  | Bench_exn -> true
  | Int_div
  | Int_rem
  | Int_compare
  | String_alloc
  | String_len
  | String_data
  | String_append
  | String_sub
  | String_concat
  | String_equal
  | String_compare
  | String_get
  | String_of_int
  | String_of_char
  | String_of_bool
  | Int_of_string
  | Char_of_code
  | Print_string
  | Print_endline
  | Print_int
  | Print_char
  | Print_newline
  | Flush
  | Flush_stdout
  | Prerr_string
  | Prerr_endline
  | Alloc_exn_unit
  | Alloc_exn_string
  | Alloc_exn_string_len
  | Exn_id
  | Exn_fresh_id
  | Test_exn_fresh_id
  | Test_exn_field
  | Take_pending_exn
  | Match_failure
  | Reached_error
  | Runtime_error
  | Quote_build
  | Quote_build_captured
  | Quote_deserialize
  | Code_erase
  | Code_erase_run
  | Data_stack_contains -> false
;;

let isolated (program : Core_ir.Program.t) =
  (not (Array.is_empty program.externs))
  || Map.exists program.functions ~f:(fun (fn : Core_ir.Fn.t) ->
    Array.exists fn.blocks ~f:(fun (block : Core_ir.Block.t) ->
      Array.exists block.instrs ~f:(fun (i : Core_ir.Instr.t) ->
        match i.op with
        | Runtime_call { fn; _ } -> needs_process fn
        | _ -> false)))
;;

let emit_ir ?runtime_codegen ?(extra_exprs = []) driver =
  let rt = Runtime_eval.of_interpreter (Driver.interpreter driver) in
  Exn.protect
    ~finally:(fun () -> Runtime_eval.destroy rt)
    ~f:(fun () ->
      let program =
        Core_ir.Lower.of_lower
          (Runtime_eval.lower rt)
          ~state:(Runtime_eval.runtime_state rt)
          ~toplevels:(Driver.eval_order driver)
          ~extra_exprs
          ?runtime_codegen
          ()
        |> Or_error.ok_exn
      in
      Or_error.ok_exn (Core_ir.Verify.check_program program);
      let needs_exe = isolated program in
      if Option.is_some runtime_codegen
      then print_endline (if needs_exe then "exe" else "jit");
      let data =
        Or_error.ok_exn
          (Stag_llvm.Compile.emit_llvm_ir
             ~runtime_codegen:(needs_exe && Option.is_some runtime_codegen)
             program)
      in
      Out_channel.write_all "program.ll" ~data)
;;

let () =
  let argv = Sys.get_argv () in
  if String.equal argv.(1) "link"
  then (
    Or_error.ok_exn
      (Stag_llvm.Compile.ir_to_exe
         ~opt_level:O0
         ~runtime_codegen:true
         ~rt_lib:argv.(2)
         (In_channel.read_all "program.ll")
         ~output:"guest");
    exit 0);
  let interpreter =
    match argv.(1) with
    | "treewalk" -> Stag_treewalk.interpreter
    | "runtime" | "ir" | "corpus" -> Runtime_eval.interpreter
    | _ -> failwith "expected treewalk, runtime, ir or corpus"
  in
  let path = argv.(2) in
  let output s =
    Out_channel.output_string stdout s;
    Out_channel.flush stdout
  in
  let file path =
    { Stag_syntax.Source_file.path; contents = In_channel.read_all path }
  in
  let corpus = String.equal argv.(1) "corpus" in
  let files =
    if corpus && Array.length argv = 5
    then [ file path; file argv.(4) ]
    else [ file path ]
  in
  let limits =
    if corpus
    then
      Some
        { Stag_common.Limits.fuel = Some 100_000_000
        ; max_depth = Some 100_000
        ; time_limit = None
        }
    else None
  in
  let output = if corpus then ignore else output in
  let driver =
    checked (Driver.check_files ~interpreter ?limits ~output files)
  in
  match argv.(1) with
  | "corpus" ->
    corpus_reference files (Option.value_exn limits);
    let source = Source.create ~expect_tests:true files in
    let runtime_codegen =
      match Array.length argv with
      | 4 | 5 ->
        Some
          { Core_ir.Runtime_codegen.program = Source.to_string source
          ; lib = argv.(3)
          }
      | _ -> failwith "expected corpus FILE JIT_LIB [INTERFACE]"
    in
    emit_ir
      ?runtime_codegen
      ~extra_exprs:(Source.extra_exprs source driver)
      driver
  | "ir" -> emit_ir driver
  | _ ->
    output "ready\n";
    Or_error.ok_exn (Driver.eval driver)
;;
