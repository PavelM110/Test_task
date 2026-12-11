#include <windows.h>
#include <stdio.h>
#include <wchar.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

/* A separate service name avoids modifying an existing HWiNFO service. */
static const wchar_t SERVICE_NAME[] = L"HwinfoAssignment";
static const wchar_t DEVICE_PATH[] = L"\\\\.\\HWiNFO32";

typedef struct {
    DWORD index;
    DWORD reserved;
    ULONGLONG value;
} MSR_REQUEST;

typedef struct {
    DWORD port;
    DWORD value;
} PORT_REQUEST;

typedef struct {
    ULONGLONG address;
    DWORD value;
    DWORD reserved;
} MEMORY_REQUEST;

typedef struct {
    ULONGLONG address;
    DWORD size;
    BYTE data[65536];
} MEMORY_READ_REQUEST;

_Static_assert(sizeof(MSR_REQUEST) == 16, "MSR_REQUEST must be 16 bytes");

_Static_assert(offsetof(MSR_REQUEST, value) == 8, "MSR value must be at offset 8");

_Static_assert(sizeof(PORT_REQUEST) == 8, "PORT_REQUEST must be 8 bytes");

_Static_assert(offsetof(PORT_REQUEST, value) == 4, "Port value must be at offset 4");

_Static_assert(sizeof(MEMORY_REQUEST) == 16, "MEMORY_REQUEST must be 16 bytes");

_Static_assert(offsetof(MEMORY_REQUEST, value) == 8, "Memory value must be at offset 8");

_Static_assert(sizeof(MEMORY_READ_REQUEST) == 65552, "Memory read buffer must be 65552 bytes");

_Static_assert(offsetof(MEMORY_READ_REQUEST, data) == 12, "Memory data must be at offset 12");

static int report_error(const wchar_t *operation, DWORD error){
    wchar_t *message = NULL;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                   FORMAT_MESSAGE_IGNORE_INSERTS, NULL, error, 0,
                   (LPWSTR)&message, 0, NULL);
    fwprintf(stderr, L"%ls failed (Win32 %lu): %ls\n", operation,
             error, message ? message : L"No description available");
    if (message) LocalFree(message);
    return 1;
}

static int parse_dword(const wchar_t *text, DWORD *value){
    if (text == NULL || text[0] < L'0' || text[0] > L'9'){
        return 1;
    }

    int base = 10;
    if (text[0] == L'0' && (text[1] == L'x' || text[1] == L'X')){
        base = 16;
    }

    wchar_t *end = NULL;
    errno = 0;

    unsigned long long parsed = wcstoull(text, &end, base);

    if (errno == ERANGE || end == text || *end != L'\0' || parsed > MAXDWORD){
        return 1;
    }

    *value = (DWORD)parsed;
    return 0;
}

static int parse_u64(const wchar_t *text, ULONGLONG *value){
    if (text == NULL || text[0] < L'0' || text[0] > L'9'){
        return 1;
    }

    int base = 10;
    if (text[0] == L'0' && (text[1] == L'x' || text[1] == L'X')){
        base = 16;
    }

    wchar_t *end = NULL;
    errno = 0;

    unsigned long long parsed = wcstoull(text, &end, base);

    if (errno == ERANGE || end == text || *end != L'\0'){
        return 1;
    }

    *value = (ULONGLONG)parsed;
    return 0;
}

static void usage(void){
    wprintf(L"hwinfo-cli - driver assignment, initial implementation\n\n"
            L"  install <driver.sys>                 Register a demand-start kernel service\n"
            L"  start                                Load the registered driver\n"
            L"  status                               Show service state\n"
            L"  probe                                Query the driver identification value\n"
            L"  stop                                 Unload the driver\n"
            L"  uninstall                            Delete a stopped service registration\n"
            L"  help                                 Show this help\n"
            L"  msr-read <index>                     Read an MSR\n"
            L"  msr-write <index> <value>            Write an MSR\n"
            L"  port-read <port> <size>              Read an I/O port (1, 2 or 4 bytes)\n"
            L"  port-write <port> <size> <value>     Write an I/O port (1, 2 or 4 bytes)\n"
            L"  mem-read <address> <size>            Read size bytes of physical memory\n"
            L"  mem-write <address> <file>           Write binary file to physical memory\n"
            L"\nService: %ls\nDevice: %ls\n",
            SERVICE_NAME, DEVICE_PATH);
}

static int install_service(const wchar_t *path){
    wchar_t absolute[32768];
    DWORD length = GetFullPathNameW(path, ARRAYSIZE(absolute), absolute, NULL);
    if (!length) return report_error(L"GetFullPathName", GetLastError());
    if (length >= ARRAYSIZE(absolute))
        return report_error(L"Driver path", ERROR_FILENAME_EXCED_RANGE);
    DWORD attributes = GetFileAttributesW(absolute);
    if (attributes == INVALID_FILE_ATTRIBUTES)
        return report_error(L"Driver file", GetLastError());
    if (attributes & FILE_ATTRIBUTE_DIRECTORY)
        return report_error(L"Driver file", ERROR_DIRECTORY);

    SC_HANDLE manager = OpenSCManagerW(NULL, NULL, SC_MANAGER_CREATE_SERVICE);
    if (!manager) return report_error(L"OpenSCManager", GetLastError());
    SC_HANDLE service = CreateServiceW(manager, SERVICE_NAME, L"HWiNFO driver assignment", SERVICE_QUERY_STATUS, SERVICE_KERNEL_DRIVER, SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, absolute, NULL, NULL, NULL, NULL, NULL);
    DWORD error = service ? ERROR_SUCCESS : GetLastError();
    if (service) CloseServiceHandle(service);
    CloseServiceHandle(manager);
    if (error) return report_error(L"CreateService", error);
    wprintf(L"Registered: %ls\nDriver: %ls\n", SERVICE_NAME, absolute);
    return 0;
}

static int wait_for_state(SC_HANDLE service, DWORD target)
{
    ULONGLONG deadline = GetTickCount64() + 15000;
    for (;;) {
        SERVICE_STATUS state;
        if (!QueryServiceStatus(service, &state))
            return report_error(L"QueryServiceStatus", GetLastError());
        if (state.dwCurrentState == target) return 0;
        if (target == SERVICE_RUNNING && state.dwCurrentState == SERVICE_STOPPED)
            return report_error(L"Driver start", state.dwWin32ExitCode ? state.dwWin32ExitCode : ERROR_SERVICE_NOT_ACTIVE);
        if (GetTickCount64() >= deadline)
            return report_error(L"Waiting for service state", ERROR_TIMEOUT);
        Sleep(100);
    }
}

static int service_command(const wchar_t *command){
    DWORD access = SERVICE_QUERY_STATUS;
    if (!wcscmp(command, L"start")) access |= SERVICE_START;
    if (!wcscmp(command, L"stop")) access |= SERVICE_STOP;
    if (!wcscmp(command, L"uninstall")) access |= DELETE;
    SC_HANDLE manager = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!manager) return report_error(L"OpenSCManager", GetLastError());
    SC_HANDLE service = OpenServiceW(manager, SERVICE_NAME, access);
    DWORD error = service ? ERROR_SUCCESS : GetLastError();
    CloseServiceHandle(manager);
    if (!service) return report_error(L"OpenService", error);

    int result = 0;
    SERVICE_STATUS state;
    if (!wcscmp(command, L"start")) {
        if (!StartServiceW(service, 0, NULL)) {
            error = GetLastError();
            if (error != ERROR_SERVICE_ALREADY_RUNNING)
                result = report_error(L"StartService", error);
        }
        if (!result) result = wait_for_state(service, SERVICE_RUNNING);
        if (!result) wprintf(L"Driver is running.\n");
    } else if (!wcscmp(command, L"stop")) {
        if (!ControlService(service, SERVICE_CONTROL_STOP, &state)) {
            error = GetLastError();
            if (error != ERROR_SERVICE_NOT_ACTIVE)
                result = report_error(L"ControlService", error);
        }
        if (!result) result = wait_for_state(service, SERVICE_STOPPED);
        if (!result) wprintf(L"Driver is stopped.\n");
    } else if (!QueryServiceStatus(service, &state)) {
        result = report_error(L"QueryServiceStatus", GetLastError());
    } else if (!wcscmp(command, L"uninstall")) {
        if (state.dwCurrentState != SERVICE_STOPPED) {
            fwprintf(stderr, L"Stop the service before uninstalling it.\n");
            result = 1;
        } else if (!DeleteService(service)) {
            result = report_error(L"DeleteService", GetLastError());
        } else {
            wprintf(L"Service registration marked for deletion. Driver file retained.\n");
        }
    } else {
        const wchar_t *name = L"other";
        if (state.dwCurrentState == SERVICE_STOPPED) name = L"stopped";
        if (state.dwCurrentState == SERVICE_RUNNING) name = L"running";
        if (state.dwCurrentState == SERVICE_START_PENDING) name = L"start pending";
        if (state.dwCurrentState == SERVICE_STOP_PENDING) name = L"stop pending";
        wprintf(L"Service state: %ls (%lu)\nWin32 exit code: %lu\n"
                L"Service-specific exit code: %lu\n", name, state.dwCurrentState,
                state.dwWin32ExitCode, state.dwServiceSpecificExitCode);
    }
    CloseServiceHandle(service);
    return result;
}

static HANDLE open_device(void){
    HANDLE device = CreateFileW(DEVICE_PATH, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (device == INVALID_HANDLE_VALUE) {
        report_error(L"CreateFile(device)", GetLastError());
    }
    return device;
}

static int query_driver_value(HANDLE device, DWORD *value){
    DWORD bytesReturned = 0;
    
    BOOL success = DeviceIoControl(device, 0x85FE264C, NULL, 0, value, sizeof(*value), &bytesReturned, NULL);

    if (!success){
        DWORD error = GetLastError();
        return report_error(L"DeviceIoControl", error);
    }

    if(bytesReturned != sizeof(*value)){
        fwprintf(stderr, L"Unexpected response size: %lu\n", bytesReturned);
        return 1;
    }

    return 0;
}

static int read_msr(HANDLE device, DWORD index, ULONGLONG *value){
    MSR_REQUEST request = {0};
    request.index = index;

    DWORD bytesReturned = 0;
    
    BOOL success = DeviceIoControl(device, 0x85FE2604, &request, sizeof(request), &request, sizeof(request), &bytesReturned, NULL);

    if (!success){
        DWORD error = GetLastError();
        return report_error(L"Read_MSR", error);
    }

    if(bytesReturned != sizeof(request)){
        fwprintf(stderr, L"Unexpected response size: %lu\n", bytesReturned);
        return 1;
    }

    *value = request.value;

    return 0;
}

static int write_msr(HANDLE device, DWORD index, ULONGLONG value){
    if (index >= 0x174 && index <= 0x176){
        fwprintf(stderr, L"MSR 0x174..0x176 is blocked by the driver\n");
        return 1;
    }

    MSR_REQUEST request = {0};
    request.index = index;
    request.value = value;

    DWORD bytesReturned = 0;
    
    BOOL success = DeviceIoControl(device, 0x85FE267C, &request, sizeof(request), NULL, 0, &bytesReturned, NULL);

    if (!success){
        DWORD error = GetLastError();
        return report_error(L"write_MSR", error);
    }

    if(bytesReturned != 0){
        fwprintf(stderr, L"Unexpected response size: %lu\n", bytesReturned);
        return 1;
    }

    return 0;
}

static int read_port(HANDLE device, DWORD port, DWORD width, DWORD *value){
    if (port > 0xFFFF) {
        fwprintf(stderr, L"Port must be between 0 and 0xFFFF\n");
        return 1;
    }

    DWORD ioctlCode;

    switch (width){
        case 8:
            ioctlCode = 0x85FE2614;
            break;
        
        case 16:
            ioctlCode = 0x85FE2618;
            break;
        
        case 32:
            ioctlCode = 0x85FE261C;
            break;

        default:
            fwprintf(stderr, L"Width must be 8, 16 or 32\n");
            return 1;
    }

    PORT_REQUEST request = {0};
    request.port = port;

    DWORD bytesReturned = 0;
    
    BOOL success = DeviceIoControl(device, ioctlCode, &request, sizeof(request), &request, sizeof(request), &bytesReturned, NULL);

    if (!success){
        DWORD error = GetLastError();
        return report_error(L"read_port", error);
    }

    if(bytesReturned != sizeof(request)){
        fwprintf(stderr, L"Unexpected response size: %lu\n", bytesReturned);
        return 1;
    }

    *value = request.value;
    return 0;
}

static int write_port(HANDLE device, DWORD port, DWORD width, DWORD value){
    if (port > 0xFFFF) {
        fwprintf(stderr, L"Port must be between 0 and 0xFFFF\n");
        return 1;
    }

    DWORD ioctlCode;

    switch (width){
        case 8:
            ioctlCode = 0x85FE2624;
            break;
        
        case 16:
            ioctlCode = 0x85FE2628;
            break;
        
        case 32:
            ioctlCode = 0x85FE262C;
            break;

        default:
            fwprintf(stderr, L"Width must be 8, 16 or 32\n");
            return 1;
    }

    if ((width == 8 && value > 0xFF) || (width == 16 && value > 0xFFFF)) {
        fwprintf(stderr, L"Value does not fit the selected width\n");
        return 1;
    }

    PORT_REQUEST request = {0};
    request.port = port;
    request.value = value;

    DWORD bytesReturned = 0;
    
    BOOL success = DeviceIoControl(device, ioctlCode, &request, sizeof(request), NULL, 0, &bytesReturned, NULL);

    if (!success){
        DWORD error = GetLastError();
        return report_error(L"write_port", error);
    }

    if(bytesReturned != 0){
        fwprintf(stderr, L"Unexpected response size: %lu\n", bytesReturned);
        return 1;
    }

    return 0;
}

static int read_memory_dword(HANDLE device, ULONGLONG address, DWORD *value){
    if (address == 0 || address > (~(ULONGLONG)0 - 3)){
        fwprintf(stderr, L"Invalid physical address for a 4-byte read\n");
        return 1;
    }

    MEMORY_REQUEST request = {0};
    request.address = address;

    DWORD bytesReturned = 0;
    
    BOOL success = DeviceIoControl(device, 0x85FE2664, &request, sizeof(request), &request, sizeof(request), &bytesReturned, NULL);

    if (!success){
        DWORD error = GetLastError();
        return report_error(L"read_memory_dword", error);
    }

    if(bytesReturned != sizeof(request)){
        fwprintf(stderr, L"Unexpected response size: %lu\n", bytesReturned);
        return 1;
    }

    *value = request.value;
    return 0;
}

static int write_memory_dword(HANDLE device, ULONGLONG address, DWORD value){
    if (address == 0 || address > (~(ULONGLONG)0 - 3)){
        fwprintf(stderr, L"Invalid physical address for a 4-byte write\n");
        return 1;
    }

    MEMORY_REQUEST request = {0};
    request.address = address;
    request.value = value;

    DWORD bytesReturned = 0;
    
    BOOL success = DeviceIoControl(device, 0x85FE2668, &request, sizeof(request), &request, sizeof(request), &bytesReturned, NULL);

    if (!success){
        DWORD error = GetLastError();
        return report_error(L"write_memory_dword", error);
    }

    if(bytesReturned != sizeof(request)){
        fwprintf(stderr, L"Unexpected response size: %lu\n", bytesReturned);
        return 1;
    }

    return 0;
}

static int read_memory_block(HANDLE device, ULONGLONG address, DWORD size, BYTE *buffer){
    if (buffer == NULL || size == 0 || size > 65536){
        fwprintf(stderr, L"Buffer is required; size must be 1..65536 bytes\n");
        return 1;
    }

    if (address == 0 || address > (~(ULONGLONG)0 - (size - 1))){
        fwprintf(stderr, L"Invalid physical memory range\n");
        return 1;
    }

    MEMORY_READ_REQUEST *request = calloc(1, sizeof(*request));
    if (request == NULL){
        fwprintf(stderr, L"Cannot allocate request buffer\n");
        return 1;
    }

    request->address = address;
    request->size = size;
    DWORD bytesReturned = 0;
    
    BOOL success = DeviceIoControl(device, 0x85FE2608, request, sizeof(*request), request, sizeof(*request), &bytesReturned, NULL);

    if (!success){
        DWORD error = GetLastError();
        free(request);
        return report_error(L"read_memory_block", error);
    }

    if(bytesReturned != sizeof(*request)){
        fwprintf(stderr, L"Unexpected response size: %lu\n", bytesReturned);
        free(request);
        return 1;
    }

    memcpy(buffer, request->data, size);
    free(request);
    return 0; 
}

static int read_memory(HANDLE device, ULONGLONG address, DWORD size, BYTE *buffer){
    if (buffer == NULL || size == 0){
        fwprintf(stderr, L"Buffer is required; size must be positive\n");
        return 1;
    }

    if (address == 0 || address > (~(ULONGLONG)0 - (size - 1))){
        fwprintf(stderr, L"Invalid physical memory range\n");
        return 1;
    }

    DWORD offset = 0;

    while (offset < size){
        DWORD chunk = size - offset;
        if (chunk > 65536){
            chunk = 65536;
        }

        int result = read_memory_block(device, address + offset, chunk, buffer + offset);
        if (result != 0){
            return result;
        }

        offset += chunk;
    }

    return 0;
}

static int write_memory(HANDLE device, ULONGLONG address, DWORD size, const BYTE *buffer){
    if (buffer == NULL || size == 0){
        fwprintf(stderr, L"Buffer is required; size must be positive\n");
        return 1;
    }

    if (address == 0 || address > (~(ULONGLONG)0 - (size - 1))){
        fwprintf(stderr, L"Invalid physical memory range\n");
        return 1;
    }

    if (size < 4){
        DWORD value = 0;

        int result = read_memory_dword(device, address, &value);
        if (result != 0){
            return result;
        }

        memcpy(&value, buffer, size);
        return write_memory_dword(device, address, value);
    }

    DWORD remained = size % 4;
    DWORD fullsize = size - remained;

    for (DWORD offset = 0; offset < fullsize; offset += 4){
        DWORD value = 0;
        memcpy(&value, buffer + offset, sizeof(value));

        int result = write_memory_dword(device, address + offset, value);
        if (result != 0){
            return result;
        }
    }

    if (remained != 0){
        DWORD value = 0;
        memcpy(&value, buffer + size - 4, sizeof(value));

        int result = write_memory_dword(device, address + size - 4, value);
        if (result != 0){
            return result;
        }
    }

    return 0;
}

static int probe_device(void){
    HANDLE device = open_device();
    if (device == INVALID_HANDLE_VALUE){
        return 1;
    }
    
    DWORD value = 0;

    int result = query_driver_value(device, &value);
    CloseHandle(device);

    if (result != 0){
        return result;
    }
    
    wprintf(L"Driver returned: %lu\n", value);

    return 0;
}

static int command_read_msr(DWORD index){
    HANDLE device = open_device();
    if (device == INVALID_HANDLE_VALUE){
        return 1;
    }

    ULONGLONG value = 0;

    int result = read_msr(device, index, &value);
    CloseHandle(device);

    if (result != 0){
        return result;
    }
    
    wprintf(L"MSR 0x%lX = 0x%016llX\n", index, value);

    return 0;
}

static int command_write_msr(DWORD index, ULONGLONG value){
    HANDLE device = open_device();
    if (device == INVALID_HANDLE_VALUE){
        return 1;
    }

    int result = write_msr(device, index, value);
    CloseHandle(device);

    if (result != 0){
        return result;
    }
    
    wprintf(L"Wrote 0x%016llX to MSR 0x%lX\n", value, index);

    return 0;
}

static int command_read_port(DWORD port, DWORD sizeBytes){
    HANDLE device = open_device();
    if (device == INVALID_HANDLE_VALUE){
        return 1;
    }

    DWORD value = 0;

    int result = read_port(device, port, sizeBytes * 8, &value);
    CloseHandle(device);

    if (result != 0){
        return result;
    }
    
    wprintf(L"Port 0x%04lX (%lu bytes) = 0x%08lX\n", port, sizeBytes, value);

    return 0;
}

static int command_write_port(DWORD port, DWORD sizeBytes, DWORD value){
    HANDLE device = open_device();
    if (device == INVALID_HANDLE_VALUE){
        return 1;
    }

    int result = write_port(device, port, sizeBytes * 8, value);
    CloseHandle(device);

    if (result != 0){
        return result;
    }
    
    wprintf(L"Wrote 0x%08lX to port 0x%04lX (%lu bytes)\n", value, port, sizeBytes);

    return 0;
}

static int command_read_memory(ULONGLONG address, DWORD size){
    BYTE *buffer = malloc(size);
    if (buffer == NULL){
        fwprintf(stderr, L"Cannot allocate memory buffer\n");
        return 1;
    }

    HANDLE device = open_device();
    if (device == INVALID_HANDLE_VALUE){
        free(buffer);
        return 1;
    }

    int result = read_memory(device, address, size, buffer);
    CloseHandle(device);

    if (result != 0){
        free(buffer);
        return result;
    }

    for (DWORD i = 0; i < size; i++){
        if (i % 16 == 0){
            wprintf(L"%016llX: ", address + i);
        }

        wprintf(L"%02X ", (unsigned int)buffer[i]);

        if (i % 16 == 15 || i == size - 1){
            wprintf(L"\n");
        }
    }

    free(buffer);
    return 0;
}

static int command_write_memory(ULONGLONG address, const wchar_t *path){
    FILE *file = NULL;
    errno_t error = _wfopen_s(&file, path, L"rb");

    if (error != 0){
        fwprintf(stderr, L"Cannot open input file (error %d)\n", error);
        return 1;
    }

    if (_fseeki64(file, 0, SEEK_END) != 0){
        fwprintf(stderr, L"Cannot seek to end of input file\n");
        fclose(file);
        return 1;
    }

    __int64 fileSize = _ftelli64(file);

    if (fileSize < 1 || fileSize > MAXDWORD){
        fwprintf(stderr, L"Invalid file size\n");
        fclose(file);
        return 1;
    }

    if (_fseeki64(file, 0, SEEK_SET) != 0){
        fwprintf(stderr, L"Cannot seek to beginning of input file\n");
        fclose(file);
        return 1;
    }

    DWORD size = (DWORD)fileSize;

    if (address == 0 || address > (~(ULONGLONG)0 - (size - 1))){
        fwprintf(stderr, L"Invalid physical memory range\n");
        fclose(file);
        return 1;
    }
    
    BYTE *buffer = malloc(size);
    if (buffer == NULL){
        fwprintf(stderr, L"Cannot allocate input buffer\n");
        fclose(file);
        return 1;
    }

    size_t bytesRead = fread(buffer, 1, size, file);
    int readError = ferror(file);
    fclose(file);

    if (readError != 0 || bytesRead != size){
        fwprintf(stderr, L"Cannot read the complete input file\n");
        free(buffer);
        return 1;
    }

    HANDLE device = open_device();
    if (device == INVALID_HANDLE_VALUE){
        free(buffer);
        return 1;
    }

    int result = write_memory(device, address, size, buffer);
    CloseHandle(device);
    free(buffer);

    if (result != 0){
        fwprintf(stderr, L"Memory write failed; part of the range may already have been written\n");
        return result;
    }

    wprintf(L"Wrote %lu bytes to physical address 0x%016llX\n", size, address);

    return 0;
}

int wmain(int argc, wchar_t **argv){
    if (argc == 1 || (argc == 2 && !wcscmp(argv[1], L"help"))) {
        usage();
        return 0;
    }
    if (argc == 3 && !wcscmp(argv[1], L"install")) {
        return install_service(argv[2]);
    }
    if (argc == 2 && !wcscmp(argv[1], L"probe")){
        return probe_device();
    }
    if (argc == 2 && (!wcscmp(argv[1], L"start") || !wcscmp(argv[1], L"stop") || !wcscmp(argv[1], L"status") || !wcscmp(argv[1], L"uninstall"))) {
        return service_command(argv[1]);
    }
    if (argc >= 2 && !wcscmp(argv[1], L"msr-read")){
        if (argc != 3){
            fwprintf(stderr, L"Usage: .\\hwinfo-cli msr-read <index>\n");
            return 2;
        }

        DWORD index = 0;

        if (parse_dword(argv[2], &index) != 0){
            fwprintf(stderr, L"Invalid MSR index\n");
            return 2;
        }

        return command_read_msr(index);
    }
    if (argc >= 2 && !wcscmp(argv[1], L"msr-write")){
        if (argc != 4){
            fwprintf(stderr, L"Usage: .\\hwinfo-cli msr-write <index> <value>\n");
            return 2;
        }

        DWORD index = 0;
        ULONGLONG value = 0;

        if (parse_dword(argv[2], &index) || parse_u64(argv[3], &value)){
            fwprintf(stderr, L"Invalid index or value\n");
            return 2;
        }

        if (index >= 0x174 && index <= 0x176){
            fwprintf(stderr, L"MSR 0x174..0x176 is blocked by the driver\n");
            return 2;
        }

        return command_write_msr(index, value);
    }
    if (argc >= 2 && !wcscmp(argv[1], L"port-read")){
        if (argc != 4){
            fwprintf(stderr, L"Usage: .\\hwinfo-cli port-read <port> <size>\n");
            return 2;
        }

        DWORD port = 0;
        DWORD sizeBytes = 0;

        if (parse_dword(argv[2], &port) || parse_dword(argv[3], &sizeBytes)){
            fwprintf(stderr, L"Invalid port or size\n");
            return 2;
        }

        if (port > 0xFFFF || (sizeBytes != 1 && sizeBytes != 2 && sizeBytes != 4)){
            fwprintf(stderr, L"Port must be 0..0xFFFF; size must be 1, 2 or 4 bytes\n");
            return 2;
        }

        return command_read_port(port, sizeBytes);
    }
    if (argc >= 2 && !wcscmp(argv[1], L"port-write")){
        if (argc != 5){
            fwprintf(stderr, L"Usage: .\\hwinfo-cli port-write <port> <size> <value>\n");
            return 2;
        }

        DWORD port = 0;
        DWORD sizeBytes = 0;
        DWORD value = 0;

        if (parse_dword(argv[2], &port) || parse_dword(argv[3], &sizeBytes) || parse_dword(argv[4], &value)){
            fwprintf(stderr, L"Invalid port, size or value\n");
            return 2;
        }

        if (port > 0xFFFF || (sizeBytes != 1 && sizeBytes != 2 && sizeBytes != 4)){
            fwprintf(stderr, L"Port must be 0..0xFFFF; size must be 1, 2 or 4 bytes\n");
            return 2;
        }

        if ((sizeBytes == 1 && value > 0xFF) || (sizeBytes == 2 && value > 0xFFFF)){
            fwprintf(stderr, L"Value does not fit the selected byte size\n");
            return 2;
        }

        return command_write_port(port, sizeBytes, value);
    }
    if (argc >= 2 && !wcscmp(argv[1], L"mem-read")){
        if (argc != 4){
            fwprintf(stderr, L"Usage: .\\hwinfo-cli mem-read <address> <size>\n");
            return 2;
        }

        ULONGLONG address = 0;
        DWORD size = 0;

        if (parse_u64(argv[2], &address) || parse_dword(argv[3], &size)){
            fwprintf(stderr, L"Invalid address or size\n");
            return 2;
        }

        if (size == 0){
            fwprintf(stderr, L"Size must be at least 1 byte\n");
            return 2;
        }

        if (address == 0 || address > (~(ULONGLONG)0 - (size - 1))){
            fwprintf(stderr, L"Cannot read this address\n");
            return 2;
        }

        return command_read_memory(address, size);
    }
    if (argc >= 2 && !wcscmp(argv[1], L"mem-write")){
        if (argc != 4){
            fwprintf(stderr, L"Usage: .\\hwinfo-cli mem-write <address> <file>\n");
            return 2;
        }

        ULONGLONG address = 0;

        if (parse_u64(argv[2], &address) != 0 || address == 0){
            fwprintf(stderr, L"Invalid address\n");
            return 2;
        }

        return command_write_memory(address, argv[3]);
    }
    
    fwprintf(stderr, L"Unknown command or invalid arguments\n");
    usage();
    return 2;
}
