// Debian links python3 at a fixed address, which cannot be mapped in an iOS app.
// The same interpreter from the shared library can.
int Py_BytesMain(int argc, char **argv);
int main(int argc, char **argv) { return Py_BytesMain(argc, argv); }
