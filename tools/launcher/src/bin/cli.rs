//! (afterglow) The CLI entrypoint for the launcher (`ag_launcher`).
fn main() {
    std::process::exit(afterglow_launcher::cli::run());
}
