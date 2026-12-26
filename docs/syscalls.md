# System Calls

## Starting a Process

When a program calls exec(path, argv, argc), the program gets replaced by the program at `path`, and argv/argc are pushed to the stack. A standard C program can access argv and argc like ususal.

```c
int main(char **argv, int argc);
```

Exec will only ever return on failure. To preserve the current running process (and/or create a new process), you must first call fork(), which will create a copy of the current process, and resume execution at the same address. The parent will recieve the PID of the child, and the child will recieve `0` in the `eax` register.

## Syscalls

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
| Chdir   | 9   | path      | -       | -      | -     | -   | Change Process's Current Working Directory to path
| Fork    | 10   | -         | -       | -      | -     | -   | Fork current process            |
| Exec    | 11  | filename  | argv    | argc   | -     | -   | Load and execute file           |
| Kill    | 12  | pid       | -       | -      | -     | -   | Terminate process by PID        |
| Waitpid | 13  | pid       | -       | -      | -     | -   | Wait for process to exit        |
| Mmap    | 14  | -         | -       | -      | -     | -   | Map memory (not implemented)    |
| Malloc  | 15  | size      | -       | -      | -     | -   | Allocate user memory            |
| Free    | 16  | ptr       | -       | -      | -     | -   | Free user memory                |
| Dup     | 17  | src_fd    | dest_fd | -      | -     | -   | Duplicate file descriptor       |
| Modload | 18  | fd        | -       | -      | -     | -   | Load kernel module              |
| Modkill | 19  | -         | -       | -      | -     | -   | Unload module (not implemented) |
