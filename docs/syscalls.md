# System Calls

Userspace programs interface with the kernel via the System Call API.

To call this API, invoke interrupt 0x80 with the registers set to the values below. Invoking an interrupt yields the remaining scheduled time.

| Name    | EAX | EBX       | ECX     | EDX    | ESI   | EDI | Description                     |
|---------|-----|-----------|---------|--------|-------|-----|---------------------------------|
| Exit    | 0   | exit_code | -       | -      | -     | -   | Exit current process            |
| Open    | 1   | path      | -       | -      | -     | -   | Open file by path               |
| Close   | 2   | fd        | -       | -      | -     | -   | Close file descriptor           |
| Read    | 3   | fd        | buffer  | offset | count | -   | Read from file                  |
| Write   | 4   | fd        | buffer  | offset | count | -   | Write to file                   |
| Remove  | 5   | path      | -       | -      | -     | -   | Delete file                     |
| Create  | 6   | path      | flags   | -      | -     | -   | Create file                     |
| Readdir | 7   | fd        | buffer  | offset | count | -   | Read directory entries          |
| Stat    | 8   | fd        | out     | -      | -     | -   | Get file metadata               |
| Fork    | 9   | -         | -       | -      | -     | -   | Fork current process            |
| Exec    | 10  | filename  | argv    | argc   | -     | -   | Load and execute file           |
| Kill    | 11  | pid       | -       | -      | -     | -   | Terminate process by PID        |
| Waitpid | 12  | pid       | -       | -      | -     | -   | Wait for process to exit        |
| Mmap    | 13  | -         | -       | -      | -     | -   | Map memory (not implemented)    |
| Malloc  | 14  | size      | -       | -      | -     | -   | Allocate user memory            |
| Free    | 15  | ptr       | -       | -      | -     | -   | Free user memory                |
| Dup     | 16  | src_fd    | dest_fd | -      | -     | -   | Duplicate file descriptor       |
| Modload | 17  | fd        | -       | -      | -     | -   | Load kernel module              |
| Modkill | 18  | -         | -       | -      | -     | -   | Unload module (not implemented) |
