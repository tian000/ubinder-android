#include <stdint.h>
#include <stddef.h>

typedef struct AIBinder AIBinder;
typedef struct AIBinder_Class AIBinder_Class;
typedef struct AParcel AParcel;
typedef int32_t binder_status_t;
typedef uint32_t transaction_code_t;

typedef void *(*AIBinder_Class_onCreate)(void *args);
typedef void (*AIBinder_Class_onDestroy)(void *userData);
typedef binder_status_t (*AIBinder_Class_onTransact)(AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out);

extern AIBinder_Class *AIBinder_Class_define(const char *interfaceDescriptor, AIBinder_Class_onCreate, AIBinder_Class_onDestroy, AIBinder_Class_onTransact);
extern AIBinder *AIBinder_new(const AIBinder_Class *clazz, void *args);
extern binder_status_t AServiceManager_addService(AIBinder *binder, const char *instance);
extern void ABinderProcess_setThreadPoolMaxThreadCount(uint32_t numThreads);
extern void ABinderProcess_joinThreadPool(void);
extern binder_status_t AParcel_writeInt32(AParcel *parcel, int32_t value);
extern binder_status_t AParcel_writeBool(AParcel *parcel, uint8_t value);
extern binder_status_t AParcel_writeString(AParcel *parcel, const char *string, int32_t length);
extern void _exit(int status);

static void *on_create(void *args) { return args; }
static void on_destroy(void *userData) { (void)userData; }

static binder_status_t on_transact(AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out) {
    (void)binder; (void)in;
    if (code == 1) { // isAlive() -> true
        AParcel_writeInt32(out, 0); // EX_NONE
        AParcel_writeBool(out, 1);
    } else if (code == 16777215) { // getInterfaceVersion()
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, 12);
    } else if (code == 16777214) { // getInterfaceHash()
        AParcel_writeInt32(out, 0);
        AParcel_writeString(out, "38614f80a23b92603d4851177e57c460aec1b606", 40);
    } else {
        // Generic EX_NONE + zeroed return payload
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, 0);
    }
    return 0;
}

int main(void) {
    ABinderProcess_setThreadPoolMaxThreadCount(4);
    AIBinder_Class *cls = AIBinder_Class_define("android.net.INetd", on_create, on_destroy, on_transact);
    AIBinder *binder = AIBinder_new(cls, NULL);
    AServiceManager_addService(binder, "netd");
    AIBinder_Class *dns_cls = AIBinder_Class_define("android.net.IDnsResolver", on_create, on_destroy, on_transact);
    AIBinder *dns_binder = AIBinder_new(dns_cls, NULL);
    AServiceManager_addService(dns_binder, "dnsresolver");
    AIBinder_Class *ap_cls = AIBinder_Class_define("android.media.IAudioPolicyService", on_create, on_destroy, on_transact);
    AServiceManager_addService(AIBinder_new(ap_cls, NULL), "media.audio_policy");
    AIBinder_Class *af_cls = AIBinder_Class_define("android.media.IAudioFlingerService", on_create, on_destroy, on_transact);
    AServiceManager_addService(AIBinder_new(af_cls, NULL), "media.audio_flinger");
    ABinderProcess_joinThreadPool();
    return 0;
}

void _start(void) {
    _exit(main());
}
