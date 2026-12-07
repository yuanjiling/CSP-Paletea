#pragma once

// Clean-room C ABI header matching the Clip Studio Paint TriglavPlugIn SDK
// entry point and core filter/offscreen service contracts.
// Plugins compiled as x64 Windows DLLs and placed in <CSP>\PlugIn\PAINT\
// export `TriglavPluginCall`.

#include <cstdint>

#ifdef __cplusplus
extern "C" {
#endif

typedef int32_t  TriglavPlugInInt;
typedef uint32_t TriglavPlugInUInt;
typedef int8_t   TriglavPlugInBool;
typedef double   TriglavPlugInDouble;
typedef void*    TriglavPlugInPtr;
typedef void*    TriglavPlugInHostObject;
typedef void*    TriglavPlugInStringObject;
typedef void*    TriglavPlugInOffscreenObject;
typedef void*    TriglavPlugInPropertyObject;
typedef int32_t  TriglavPlugInErrorCode;

enum : TriglavPlugInInt {
    kTriglavPlugInCallResultFailed  = 0,
    kTriglavPlugInCallResultSuccess = 1
};

enum : TriglavPlugInInt {
    kTriglavPlugInSelectorModuleInitialize = 1,
    kTriglavPlugInSelectorModuleTerminate  = 2,
    kTriglavPlugInSelectorFilterInitialize = 3,
    kTriglavPlugInSelectorFilterTerminate  = 4,
    kTriglavPlugInSelectorFilterRun        = 5
};

enum : TriglavPlugInInt {
    kTriglavPlugInFilterRunProcessStateStart    = 1,
    kTriglavPlugInFilterRunProcessStateContinue = 2,
    kTriglavPlugInFilterRunProcessStateRestart  = 3,
    kTriglavPlugInFilterRunProcessStateEnd      = 4
};

enum : TriglavPlugInInt {
    kTriglavPlugInFilterRunResultContinue = 1,
    kTriglavPlugInFilterRunResultRestart  = 2,
    kTriglavPlugInFilterRunResultExit     = 3
};

enum : TriglavPlugInInt {
    kTriglavPlugInFilterTargetColorAlpha = 1,
    kTriglavPlugInFilterTargetColor      = 2,
    kTriglavPlugInFilterTargetAlpha      = 3
};

struct TriglavPlugInRect {
    TriglavPlugInInt left;
    TriglavPlugInInt top;
    TriglavPlugInInt right;
    TriglavPlugInInt bottom;
};

struct TriglavPlugInPoint {
    TriglavPlugInInt x;
    TriglavPlugInInt y;
};

struct TriglavPlugInOffscreenService {
    // Retrieves image dimensions of an offscreen layer buffer.
    void (*getExtentRectProc)(
        TriglavPlugInRect* rect,
        TriglavPlugInOffscreenObject offscreenObject);

    // Retrieves the block rectangle covering a given point.
    void (*getBlockRectProc)(
        TriglavPlugInRect* blockRect,
        TriglavPlugInInt* blockIndex,
        TriglavPlugInOffscreenObject offscreenObject,
        const TriglavPlugInPoint* pos,
        const TriglavPlugInRect* extentRect);

    // Retrieves RGB pixel data pointer & row/pixel byte strides for a block.
    void (*getBlockImageProc)(
        TriglavPlugInPtr* imageAddress,
        TriglavPlugInInt* rowBytes,
        TriglavPlugInInt* pixelBytes,
        TriglavPlugInRect* rect,
        TriglavPlugInOffscreenObject offscreenObject,
        const TriglavPlugInPoint* pos);

    // Retrieves Alpha pixel data pointer & row/pixel byte strides for a block.
    void (*getBlockAlphaProc)(
        TriglavPlugInPtr* alphaAddress,
        TriglavPlugInInt* rowBytes,
        TriglavPlugInInt* pixelBytes,
        TriglavPlugInRect* rect,
        TriglavPlugInOffscreenObject offscreenObject,
        const TriglavPlugInPoint* pos);
};

struct TriglavPlugInFilterRunRecord {
    TriglavPlugInOffscreenObject sourceOffscreenObject;
    TriglavPlugInOffscreenObject destinationOffscreenObject;
    TriglavPlugInRect            selectAreaRect;
    TriglavPlugInBool            hasSelectArea;
};

struct TriglavPlugInModuleInitializeRecord {
    TriglavPlugInHostObject hostObject;
    TriglavPlugInInt        hostVersion;
    const char*             moduleID;
    const char*             moduleKind;
};

struct TriglavPlugInRecordSuite {
    TriglavPlugInModuleInitializeRecord* moduleInitializeRecord;
    TriglavPlugInFilterRunRecord*        filterRunRecord;
};

struct TriglavPlugInServiceSuite {
    TriglavPlugInOffscreenService* offscreenService;
};

struct TriglavPlugInServer {
    TriglavPlugInRecordSuite  recordSuite;
    TriglavPlugInServiceSuite serviceSuite;
    TriglavPlugInHostObject   hostObject;
};

// Standard CSP Plugin DLL entry point signature
typedef void (*TriglavPluginCallProc)(
    TriglavPlugInInt*    result,
    TriglavPlugInPtr*    data,
    TriglavPlugInInt     selector,
    TriglavPlugInServer* pluginServer,
    TriglavPlugInPtr     reserved);

#ifdef __cplusplus
}
#endif
