// Entry point of wdb_record_bench. The measured code lives in a shared library (libwdb_bench_rt) so that it is compiled and
// linked the way the layer is (position independent, thread_local through the dynamic TLS model), not as an executable
// whose linker relaxes thread_local access to a fixed offset.
extern "C" int wdb_record_bench_main(int argc, char** argv);
int main(int argc, char** argv) { return wdb_record_bench_main(argc, argv); }
