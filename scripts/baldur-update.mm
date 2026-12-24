// SPDX-License-Identifier: BSD-2-Clause-Patent
// xcrun --sdk macosx clang++ -arch arm64 -std=c++17 -O2 -framework CoreFoundation -framework IOKit baldur-update.mm -o baldur-update
// Run as root. Only the explicit "bootloader" command requests a restart.
#include <CommonCrypto/CommonDigest.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
constexpr uint32_t imageBytes = 96u << 20;
constexpr uint32_t chunkBytes = 128u << 10;
using Digest = uint8_t[CC_SHA256_DIGEST_LENGTH];
enum Operation : uint32_t { BeginBackup = 1, ReadBackup, BeginUpload, Upload, Commit, End };
struct Update {
    uint32_t op, offset;
    uint64_t address;
    Digest oldSHA256, newSHA256;
};
static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ && sizeof(void *) == 8);
static_assert(sizeof(Update) == 80 && offsetof(Update, address) == 8 &&
              offsetof(Update, oldSHA256) == 16 && offsetof(Update, newSHA256) == 48);
static_assert(imageBytes % chunkBytes == 0);

int usage(int code) {
    fputs("Usage (root)\n"
          "  baldur-update status\n"
          "  baldur-update bootloader   Prepare and run /sbin/shutdown -r now\n"
          "  baldur-update cancel       Cancel a pending bootloader request\n"
          "  baldur-update backup <new-file>\n"
          "  baldur-update install <candidate.img> <new-backup.img> <expected-sha256hex>\n"
          "  baldur-update abort        Release an idle update session\n"
          "Images are exactly 96 MiB. Install verifies readback without restarting.\n",
          code ? stderr : stdout);
    return code;
}

bool number(CFTypeRef value, uint32_t &out) {
    int64_t n = 0;
    if (!value || CFGetTypeID(value) != CFNumberGetTypeID() ||
        !CFNumberGetValue((CFNumberRef)value, kCFNumberSInt64Type, &n) ||
        n < INT32_MIN || n > UINT32_MAX) return false;
    out = static_cast<uint32_t>(n);
    return true;
}

io_service_t bootCPU() {
    io_iterator_t iter = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("ArmCpu"), &iter)
        != kIOReturnSuccess) return IO_OBJECT_NULL;
    io_service_t cpu;
    while ((cpu = IOIteratorNext(iter))) {
        CFTypeRef version = IORegistryEntryCreateCFProperty(
            cpu, CFSTR("BaldurBootControlVersion"), kCFAllocatorDefault, 0);
        uint32_t n;
        bool match = number(version, n) && n == 1;
        if (version) CFRelease(version);
        if (match) break;
        IOObjectRelease(cpu);
    }
    IOObjectRelease(iter);
    return cpu;
}

enum Control : int32_t { Cancel, Probe, Prepare };
struct Status { uint32_t resetReady, supported, armed, status, raw; };

bool control(io_service_t cpu, Control action, Status &state) {
    int32_t op = action;
    CFNumberRef value = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &op);
    if (!value) return false;
    IOReturn rc = IORegistryEntrySetCFProperty(cpu, CFSTR("BaldurBootControl"), value);
    CFRelease(value);
    CFMutableDictionaryRef props = nullptr;
    IOReturn read = IORegistryEntryCreateCFProperties(cpu, &props, kCFAllocatorDefault, 0);
    bool valid = read == kIOReturnSuccess && props &&
        number(CFDictionaryGetValue(props, CFSTR("BaldurBootResetReady")), state.resetReady) &&
        number(CFDictionaryGetValue(props, CFSTR("BaldurBootReasonSupported")), state.supported) &&
        number(CFDictionaryGetValue(props, CFSTR("BaldurBootArmed")), state.armed) &&
        number(CFDictionaryGetValue(props, CFSTR("BaldurBootControlStatus")), state.status) &&
        number(CFDictionaryGetValue(props, CFSTR("BaldurBootReasonRaw")), state.raw);
    if (props) CFRelease(props);
    if (!valid) {
        fprintf(stderr, "Cannot read boot control state action=%d set=0x%08x read=0x%08x\n",
                op, unsigned(rc), unsigned(read));
        return false;
    }
    printf("action=%d resetReady=%u supported=%u armed=%u raw=0x%08x status=0x%08x set=0x%08x\n",
           op, state.resetReady, state.supported, state.armed, state.raw, state.status, unsigned(rc));
    return rc == kIOReturnSuccess && state.status == 0;
}

bool cancel(io_service_t cpu) {
    Status s{};
    if (control(cpu, Cancel, s) && s.armed == 0) return true;
    fprintf(stderr, "Could not confirm cancellation of the bootloader request\n");
    return false;
}

bool bootloader(io_service_t cpu) {
    Status s{};
    if (!control(cpu, Probe, s) || s.resetReady != 1 || s.supported != 1 || s.raw == UINT32_MAX) {
        fprintf(stderr, "Bootloader reason unavailable. No restart requested.\n");
        return false;
    }
    if (!control(cpu, Prepare, s) || s.resetReady != 1 || s.supported != 1 ||
        s.armed != 1 || s.raw == UINT32_MAX) {
        fprintf(stderr, "Bootloader request not confirmed. Cancelling.\n");
        cancel(cpu);
        return false;
    }
    char path[] = "/sbin/shutdown", reboot[] = "-r", now[] = "now";
    char *args[] = {path, reboot, now, nullptr};
    pid_t pid;
    int err = posix_spawn(&pid, path, nullptr, nullptr, args, *_NSGetEnviron());
    if (!err) {
        int status = 0;
        pid_t result;
        do { result = waitpid(pid, &status, 0); } while (result < 0 && errno == EINTR);
        if (result == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0) return true;
        if (result < 0) perror("waitpid");
        else fprintf(stderr, "shutdown failed wait_status=%d\n", status);
    } else {
        fprintf(stderr, "shutdown failed (%s)\n", strerror(err));
    }
    cancel(cpu);
    return false;
}

bool request(io_service_t cpu, const Update &req) {
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, reinterpret_cast<const UInt8 *>(&req), sizeof(req));
    if (!data) return false;
    IOReturn rc = IORegistryEntrySetCFProperty(cpu, CFSTR("BaldurBootUpdate"), data);
    CFRelease(data);
    if (rc != kIOReturnSuccess)
        fprintf(stderr, "BaldurBootUpdate op=%u offset=%u IOReturn=0x%08x\n",
                req.op, req.offset, unsigned(rc));
    return rc == kIOReturnSuccess;
}

struct Session {
    io_service_t cpu;
    bool active = false;
    bool begin(uint8_t *image) {
        Update start{};
        start.op = BeginBackup;
        if (!request(cpu, start)) return false;
        active = true;
        return transfer(ReadBackup, image);
    }
    bool transfer(Operation op, uint8_t *image) {
        Update req{};
        req.op = op;
        for (uint32_t offset = 0; offset < imageBytes; offset += chunkBytes) {
            req.offset = offset;
            req.address = reinterpret_cast<uintptr_t>(image + offset);
            if (!request(cpu, req)) return false;
        }
        return true;
    }
    bool finish() {
        if (!active) return true;
        active = false;
        Update end{};
        end.op = End;
        return request(cpu, end);
    }
    ~Session() { finish(); }
};

bool parseDigest(const char *text, Digest &out) {
    if (strlen(text) != sizeof(out) * 2) return false;
    for (size_t i = 0; i < sizeof(out) * 2; ++i) {
        char c = text[i];
        unsigned nibble;
        if (c >= '0' && c <= '9') nibble = c - '0';
        else if (c >= 'a' && c <= 'f') nibble = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') nibble = c - 'A' + 10;
        else return false;
        if (i & 1) out[i / 2] |= nibble;
        else out[i / 2] = nibble << 4;
    }
    return true;
}

void hashImage(const char *label, const uint8_t *data, Digest &out) {
    CC_SHA256(data, imageBytes, out);
    printf("%s sha256=", label);
    for (uint8_t byte : out) printf("%02x", unsigned(byte));
    putchar('\n');
}

bool fileImage(const char *path, uint8_t *image, bool writing) {
    int fd = open(path, O_CLOEXEC | (writing ? O_WRONLY | O_CREAT | O_EXCL : O_RDONLY), 0600);
    if (fd < 0) { perror(path); return false; }
    bool ok = true;
    if (!writing) {
        struct stat st{};
        if (fstat(fd, &st)) { perror(path); ok = false; }
        else if (!S_ISREG(st.st_mode) || st.st_size != imageBytes) {
            fprintf(stderr, "%s must be a regular 96 MiB file\n", path);
            ok = false;
        }
    }
    for (uint32_t at = 0; ok && at < imageBytes;) {
        ssize_t n = writing ? write(fd, image + at, imageBytes - at)
                            : read(fd, image + at, imageBytes - at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            if (n < 0) perror(path);
            else fprintf(stderr, "%s stopped at byte %u\n", path, at);
            ok = false;
        } else at += static_cast<uint32_t>(n);
    }
    if (ok && writing && fsync(fd)) { perror("backup fsync"); ok = false; }
    if (close(fd)) { perror(path); ok = false; }
    if (!ok && writing) fprintf(stderr, "Incomplete backup at %s\n", path);
    return ok;
}

struct Image {
    uint8_t *bytes = nullptr;
    bool allocate() {
        bytes = static_cast<uint8_t *>(malloc(imageBytes));
        if (!bytes) perror("image allocation");
        return bytes != nullptr;
    }
    ~Image() { free(bytes); }
};

bool update(io_service_t cpu, const char *backup, const char *candidate, const char *hex) {
    Image payload, copy;
    Update upload{};
    upload.op = BeginUpload;
    if (candidate) {
        Digest expected;
        if (!parseDigest(hex, expected)) {
            fprintf(stderr, "Expected exactly 64 hexadecimal SHA-256 digits\n");
            return false;
        }
        if (!payload.allocate() || !fileImage(candidate, payload.bytes, false)) return false;
        hashImage("candidate", payload.bytes, upload.newSHA256);
        if (memcmp(expected, upload.newSHA256, sizeof(expected))) {
            fprintf(stderr, "Candidate SHA-256 mismatch\n");
            return false;
        }
    }
    if (!copy.allocate()) return false;
    Session session{cpu};
    if (!session.begin(copy.bytes)) return false;
    Digest original;
    hashImage("original", copy.bytes, original);
    if (!fileImage(backup, copy.bytes, true) || !fileImage(backup, copy.bytes, false)) return false;
    hashImage("backup", copy.bytes, upload.oldSHA256);
    if (memcmp(original, upload.oldSHA256, sizeof(original))) {
        fprintf(stderr, "Saved backup does not match the captured image\n");
        return false;
    }
    printf("backup saved path=%s bytes=%u\n", backup, imageBytes);
    if (!candidate) return session.finish();

    if (!request(cpu, upload) || !session.transfer(Upload, payload.bytes)) return false;
    Update commit{};
    commit.op = Commit;
    puts("Committing image and waiting for kernel verification");
    if (!request(cpu, commit) || !session.finish()) {
        fprintf(stderr, "Commit or session close failed. Keep the backup and verify before restarting.\n");
        return false;
    }
    puts("Opening an independent readback session");
    Session verify{cpu};
    if (!verify.begin(copy.bytes) || !verify.finish()) {
        fprintf(stderr, "Committed image could not be read back. Do not restart.\n");
        return false;
    }
    Digest actual;
    hashImage("readback", copy.bytes, actual);
    if (memcmp(actual, upload.newSHA256, sizeof(actual)) ||
        memcmp(payload.bytes, copy.bytes, imageBytes)) {
        fprintf(stderr, "Committed image differs from candidate. Do not restart.\n");
        return false;
    }
    puts("Install and independent readback verified. No restart requested.");
    return true;
}
} // namespace

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) return usage(2);
    const char *cmd = argv[1];
    if (!strcmp(cmd, "--help") || !strcmp(cmd, "-h")) return usage(0);
    if (!((argc == 2 && (!strcmp(cmd, "status") || !strcmp(cmd, "bootloader") ||
                        !strcmp(cmd, "cancel") || !strcmp(cmd, "abort"))) ||
          (argc == 3 && !strcmp(cmd, "backup")) || (argc == 5 && !strcmp(cmd, "install"))))
        return usage(2);
    if (geteuid() != 0) { fprintf(stderr, "Run as root\n"); return 1; }
    io_service_t cpu = bootCPU();
    if (!cpu) { fprintf(stderr, "No ArmCpu with BaldurBootControlVersion=1\n"); return 1; }
    bool ok;
    if (!strcmp(cmd, "status")) {
        Status state{};
        ok = control(cpu, Probe, state);
    } else if (!strcmp(cmd, "bootloader")) ok = bootloader(cpu);
    else if (!strcmp(cmd, "cancel")) ok = cancel(cpu);
    else if (!strcmp(cmd, "abort")) {
        Update end{};
        end.op = End;
        ok = request(cpu, end);
        if (ok) puts("Update session released");
    } else if (!strcmp(cmd, "backup")) ok = update(cpu, argv[2], nullptr, nullptr);
    else ok = update(cpu, argv[3], argv[2], argv[4]);
    IOObjectRelease(cpu);
    return ok ? 0 : 1;
}
