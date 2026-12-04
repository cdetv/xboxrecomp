# Directory listing: entries the redirect hides

Asset-free Windows regression for `g_xbox_dir_entry_redirect` (kernel.h). A
project's redirect may answer a positive value (the entry shows under the name
it wrote), 0 (under its own name) or a negative value: the entry is left out of
the title's listing. The test lists a folder of four directories through the
real NtQueryDirectoryFile thunk (ordinal 207): without a redirect all four show;
with one, the two hidden ones (the first and the last the host finds) never
show, with or without a pattern, and the renamed one is found by its new name.
A project uses this for host folders the title must not enumerate but may still
open by name through `g_xbox_path_redirect`.

```powershell
cmake -S tests/kernel_dir_hide -B build/dir-hide -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/dir-hide
ctest --test-dir build/dir-hide --output-on-failure
```
