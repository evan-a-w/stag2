open Core
module Driver = Stag_driver.Driver
module Runtime_eval = Stag_runtime_eval
module Core_ir = Stag_core_ir

let emit_ir driver =
  let rt = Runtime_eval.of_interpreter (Driver.interpreter driver) in
  Exn.protect
    ~finally:(fun () -> Runtime_eval.destroy rt)
    ~f:(fun () ->
      let program =
        Core_ir.Lower.of_lower
          (Runtime_eval.lower rt)
          ~state:(Runtime_eval.runtime_state rt)
          ~toplevels:(Driver.eval_order driver)
          ~extra_exprs:[]
          ()
        |> Or_error.ok_exn
      in
      Or_error.ok_exn (Core_ir.Verify.check_program program);
      let data = Or_error.ok_exn (Stag_llvm.Compile.emit_llvm_ir program) in
      Out_channel.write_all "program.ll" ~data)
;;

let () =
  let argv = Sys.get_argv () in
  let interpreter =
    match argv.(1) with
    | "treewalk" -> Stag_treewalk.interpreter
    | "runtime" | "ir" -> Runtime_eval.interpreter
    | _ -> failwith "expected treewalk, runtime or ir"
  in
  let path = argv.(2) in
  let output s =
    Out_channel.output_string stdout s;
    Out_channel.flush stdout
  in
  let file =
    { Stag_syntax.Source_file.path; contents = In_channel.read_all path }
  in
  match Driver.check_files ~interpreter ~output [ file ] with
  | Error errors ->
    List.iter errors ~f:(fun e -> print_s (Driver.Error.sexp_of_t e));
    exit 1
  | Ok driver when String.equal argv.(1) "ir" -> emit_ir driver
  | Ok driver ->
    output "ready\n";
    Or_error.ok_exn (Driver.eval driver)
;;
