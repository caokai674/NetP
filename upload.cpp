/**
 * upload.cpp - Upload Bandwidth Test Tool (Cross-platform)
 * Equivalent to upload.sh, wraps iperf3 client for full-speed upload test
 * 
 * Build:
 *   Windows: cl upload.cpp /Fe:upload.exe
 *            or g++ -o upload.exe upload.cpp
 *   Linux:   g++ -o upload upload.cpp (or make upload)
 * 
 * Usage: upload <server_ip> [duration] [parallel]
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#ifdef _WIN32
    #include <windows.h>
#else
    #include <sys/wait.h>
    #include <unistd.h>
#endif

// Default parameters
constexpr const char* DEFAULT_TARGET   = "154.9.26.148";
constexpr int         DEFAULT_DURATION = 6000;
constexpr int         DEFAULT_PARALLEL = 4;
constexpr const char* DEFAULT_BANDWIDTH = "5M";  // 5Mbit/s 速率限制

void print_banner(const char* target, int duration, int parallel, const char* bandwidth) {
    printf("\n");
    printf("===================================================================\n");
    printf("  Upload Bandwidth Test (Rate Limited)\n");
    printf("===================================================================\n");
    printf("  Target:   %s\n", target);
    printf("  Bandwidth: %sbit/s\n", bandwidth);
    printf("  Duration: %d seconds\n", duration);
    printf("  Parallel: %d streams\n", parallel);
    printf("\n");
    printf("Starting upload traffic...\n");
    printf("\n");
}

#ifdef _WIN32
// Windows: use CreateProcess
int run_iperf3(const char* target, int duration, int parallel, const char* bandwidth) {
    // Build command line
    char cmdline[512];
    snprintf(cmdline, sizeof(cmdline), 
             "iperf3.exe -4 -c %s -t %d -P %d -b %s",
             target, duration, parallel, bandwidth);
    
    STARTUPINFOA si = { sizeof(si) };
    PROCESS_INFORMATION pi = {};
    
    // Create process
    if (!CreateProcessA(
            nullptr,        // Application name
            cmdline,        // Command line
            nullptr,        // Process security
            nullptr,        // Thread security
            TRUE,           // Inherit handles
            0,              // Creation flags
            nullptr,        // Environment
            nullptr,        // Current directory
            &si, &pi)) {
        
        fprintf(stderr, "Error: Cannot start iperf3.exe (code: %lu)\n", GetLastError());
        fprintf(stderr, "Make sure iperf3.exe is in PATH or current directory\n");
        return 1;
    }
    
    // Wait for process
    WaitForSingleObject(pi.hProcess, INFINITE);
    
    // Get exit code
    DWORD exitCode = 0;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    
    // Cleanup handles
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    
    return static_cast<int>(exitCode);
}

#else
// Linux/macOS: use fork + exec
int run_iperf3(const char* target, int duration, int parallel, const char* bandwidth) {
    char duration_str[32];
    char parallel_str[32];
    snprintf(duration_str, sizeof(duration_str), "%d", duration);
    snprintf(parallel_str, sizeof(parallel_str), "%d", parallel);
    
    pid_t pid = fork();
    
    if (pid < 0) {
        perror("fork failed");
        return 1;
    }
    
    if (pid == 0) {
        // Child: exec iperf3
        execlp("iperf3", "iperf3", 
               "-4", "-c", target, 
               "-t", duration_str, 
               "-P", parallel_str,
               "-b", bandwidth,
               nullptr);
        // exec failed
        perror("Cannot execute iperf3");
        _exit(127);
    }
    
    // Parent: wait for child
    int status = 0;
    waitpid(pid, &status, 0);
    
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return 1;
}
#endif

void print_result(int exit_code) {
    printf("\n");
    if (exit_code == 0) {
        printf("[OK] Test completed!\n");
    } else {
        printf("[FAIL] Test failed (exit code: %d)\n", exit_code);
    }
}

void print_usage(const char* prog) {
    printf("Usage: %s <server_ip> [duration] [parallel]\n", prog);
    printf("\n");
    printf("Examples:\n");
    printf("  %s 192.168.1.100           # 6000s, 4 streams (default)\n", prog);
    printf("  %s 192.168.1.100 60        # 60s test\n", prog);
    printf("  %s 192.168.1.100 60 8      # 60s, 8 streams\n", prog);
}

int main(int argc, char* argv[]) {
    // Parse arguments
    const char* target = DEFAULT_TARGET;
    int duration = DEFAULT_DURATION;
    int parallel = DEFAULT_PARALLEL;
    
    if (argc >= 2) {
        if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        }
        target = argv[1];
    }
    if (argc >= 3) {
        duration = atoi(argv[2]);
        if (duration <= 0) duration = DEFAULT_DURATION;
    }
    if (argc >= 4) {
        parallel = atoi(argv[3]);
        if (parallel <= 0) parallel = DEFAULT_PARALLEL;
    }
    
    // Print banner
    print_banner(target, duration, parallel, DEFAULT_BANDWIDTH);
    
    // Run iperf3
    int exit_code = run_iperf3(target, duration, parallel, DEFAULT_BANDWIDTH);
    
    // Print result
    print_result(exit_code);
    
    return exit_code;
}

