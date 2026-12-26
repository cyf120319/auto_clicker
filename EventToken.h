#pragma once
// Minimal stub of the Windows SDK EventToken.h required by WebView2.h
// (only EventRegistrationToken is needed for the subset of APIs webview.h uses).
typedef struct EventRegistrationToken {
    long long value;
} EventRegistrationToken;
