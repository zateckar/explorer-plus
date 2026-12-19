#pragma once
#include <windows.h>
#include <unknwn.h>

// Windows' passkey plugin API (webauthn.dll, Windows 11 24H2 / 25H2 with the November 2025
// update and later): what Explorer Plus uses of it, declared here because MinGW's webauthn.h
// is from API version 3. Layouts follow Microsoft's webauthn.h, webauthnplugin.h and
// pluginauthenticator.idl (github.com/microsoft/webauthn; Copyright (c) Microsoft Corporation,
// MIT License). Everything is loaded from webauthn.dll at run time (wa::load()): older Windows
// simply hasn't got it. REFCLSID / REFGUID members and parameters are pointers here (the same
// ABI as C++ references).
namespace wa {

// ------------------------------------------------------------------ webauthn.h
struct RP_ENTITY_INFORMATION { DWORD dwVersion; PCWSTR pwszId, pwszName, pwszIcon; };
struct USER_ENTITY_INFORMATION { DWORD dwVersion; DWORD cbId; PBYTE pbId; PCWSTR pwszName, pwszIcon, pwszDisplayName; };
struct COSE_CREDENTIAL_PARAMETER { DWORD dwVersion; LPCWSTR pwszCredentialType; LONG lAlg; };
struct COSE_CREDENTIAL_PARAMETERS { DWORD cCredentialParameters; COSE_CREDENTIAL_PARAMETER* pCredentialParameters; };
struct CREDENTIAL { DWORD dwVersion; DWORD cbId; PBYTE pbId; LPCWSTR pwszCredentialType; };
struct CREDENTIAL_EX { DWORD dwVersion; DWORD cbId; PBYTE pbId; LPCWSTR pwszCredentialType; DWORD dwTransports; };
struct CREDENTIAL_LIST { DWORD cCredentials; CREDENTIAL_EX** ppCredentials; };
struct EXTENSION { LPCWSTR pwszExtensionIdentifier; DWORD cbExtension; PVOID pvExtension; };
struct EXTENSIONS { DWORD cExtensions; EXTENSION* pExtensions; };
struct HMAC_SECRET_SALT { DWORD cbFirst; PBYTE pbFirst; DWORD cbSecond; PBYTE pbSecond; };

constexpr DWORD kCtapTransportInternal = 0x10;
constexpr LONG kCoseES256 = -7;

constexpr DWORD kAssertionVersion = 6;
struct ASSERTION {
    DWORD dwVersion;
    DWORD cbAuthenticatorData; PBYTE pbAuthenticatorData;
    DWORD cbSignature; PBYTE pbSignature;
    CREDENTIAL Credential;
    DWORD cbUserId; PBYTE pbUserId;
    EXTENSIONS Extensions;
    DWORD cbCredLargeBlob; PBYTE pbCredLargeBlob;
    DWORD dwCredLargeBlobStatus;
    HMAC_SECRET_SALT* pHmacSecret;
    DWORD dwUsedTransport;
    DWORD cbUnsignedExtensionOutputs; PBYTE pbUnsignedExtensionOutputs;
    DWORD cbClientDataJSON; PBYTE pbClientDataJSON;
    DWORD cbAuthenticationResponseJSON; PBYTE pbAuthenticationResponseJSON;
};

constexpr DWORD kAttestationVersion = 8;
struct CREDENTIAL_ATTESTATION {
    DWORD dwVersion;
    PCWSTR pwszFormatType;
    DWORD cbAuthenticatorData; PBYTE pbAuthenticatorData;
    DWORD cbAttestation; PBYTE pbAttestation;
    DWORD dwAttestationDecodeType; PVOID pvAttestationDecode;
    DWORD cbAttestationObject; PBYTE pbAttestationObject;
    DWORD cbCredentialId; PBYTE pbCredentialId;
    EXTENSIONS Extensions;
    DWORD dwUsedTransport;
    BOOL bEpAtt, bLargeBlobSupported, bResidentKey, bPrfEnabled;
    DWORD cbUnsignedExtensionOutputs; PBYTE pbUnsignedExtensionOutputs;
    HMAC_SECRET_SALT* pHmacSecret;
    BOOL bThirdPartyPayment;
    DWORD dwTransports;
    DWORD cbClientDataJSON; PBYTE pbClientDataJSON;
    DWORD cbRegistrationResponseJSON; PBYTE pbRegistrationResponseJSON;
};

// ------------------------------------------------------------------ webauthnplugin.h
enum AUTHENTICATOR_STATE { AuthenticatorState_Disabled = 0, AuthenticatorState_Enabled };

struct PLUGIN_ADD_AUTHENTICATOR_OPTIONS {
    LPCWSTR pwszAuthenticatorName;
    const CLSID* rclsid;
    LPCWSTR pwszPluginRpId;
    LPCWSTR pwszLightThemeLogoSvg;          // base64 of an SVG
    LPCWSTR pwszDarkThemeLogoSvg;
    DWORD cbAuthenticatorInfo; const BYTE* pbAuthenticatorInfo;
    DWORD cSupportedRpIds; const LPCWSTR* ppwszSupportedRpIds;
};
struct PLUGIN_ADD_AUTHENTICATOR_RESPONSE { DWORD cbOpSignPubKey; PBYTE pbOpSignPubKey; };

struct PLUGIN_CREDENTIAL_DETAILS {
    DWORD cbCredentialId; const BYTE* pbCredentialId;
    LPCWSTR pwszRpId, pwszRpName;
    DWORD cbUserId; const BYTE* pbUserId;
    LPCWSTR pwszUserName, pwszUserDisplayName;
};

struct PLUGIN_USER_VERIFICATION_REQUEST {
    HWND hwnd;
    const GUID* rguidTransactionId;
    LPCWSTR pwszUsername;
    LPCWSTR pwszDisplayHint;
};

struct CTAPCBOR_AUTHENTICATOR_OPTIONS { DWORD dwVersion; LONG lUp, lUv, lRequireResidentKey; };
struct CTAPCBOR_ECC_PUBLIC_KEY { DWORD dwVersion; LONG lKty, lAlg, lCrv; DWORD cbX; PBYTE pbX; DWORD cbY; PBYTE pbY; };
struct CTAPCBOR_HMAC_SALT_EXTENSION {
    DWORD dwVersion; CTAPCBOR_ECC_PUBLIC_KEY* pKeyAgreement;
    DWORD cbEncryptedSalt; PBYTE pbEncryptedSalt; DWORD cbSaltAuth; PBYTE pbSaltAuth;
};

struct CTAPCBOR_MAKE_CREDENTIAL_REQUEST {
    DWORD dwVersion;
    DWORD cbRpId; PBYTE pbRpId;
    DWORD cbClientDataHash; PBYTE pbClientDataHash;
    const RP_ENTITY_INFORMATION* pRpInformation;
    const USER_ENTITY_INFORMATION* pUserInformation;
    COSE_CREDENTIAL_PARAMETERS WebAuthNCredentialParameters;
    CREDENTIAL_LIST CredentialList;
    DWORD cbCborExtensionsMap; PBYTE pbCborExtensionsMap;
    CTAPCBOR_AUTHENTICATOR_OPTIONS* pAuthenticatorOptions;
    BOOL fEmptyPinAuth;
    DWORD cbPinAuth; PBYTE pbPinAuth;
    LONG lHmacSecretExt;
    CTAPCBOR_HMAC_SALT_EXTENSION* pHmacSecretMcExtension;
    LONG lPrfExt;
    DWORD cbHmacSecretSaltValues; PBYTE pbHmacSecretSaltValues;
    DWORD dwCredProtect, dwPinProtocol, dwEnterpriseAttestation;
    DWORD cbCredBlobExt; PBYTE pbCredBlobExt;
    LONG lLargeBlobKeyExt;
    DWORD dwLargeBlobSupport;
    LONG lMinPinLengthExt;
    DWORD cbJsonExt; PBYTE pbJsonExt;
};

struct CTAPCBOR_GET_ASSERTION_REQUEST {
    DWORD dwVersion;
    PCWSTR pwszRpId;
    DWORD cbRpId; PBYTE pbRpId;
    DWORD cbClientDataHash; PBYTE pbClientDataHash;
    CREDENTIAL_LIST CredentialList;
    DWORD cbCborExtensionsMap; PBYTE pbCborExtensionsMap;
    CTAPCBOR_AUTHENTICATOR_OPTIONS* pAuthenticatorOptions;
    BOOL fEmptyPinAuth;
    DWORD cbPinAuth; PBYTE pbPinAuth;
    CTAPCBOR_HMAC_SALT_EXTENSION* pHmacSaltExtension;
    DWORD cbHmacSecretSaltValues; PBYTE pbHmacSecretSaltValues;
    DWORD dwPinProtocol;
    LONG lCredBlobExt, lLargeBlobKeyExt;
    DWORD dwCredLargeBlobOperation;
    DWORD cbCredLargeBlobCompressed; PBYTE pbCredLargeBlobCompressed;
    DWORD dwCredLargeBlobOriginalSize;
    DWORD cbJsonExt; PBYTE pbJsonExt;
};

struct CTAPCBOR_GET_ASSERTION_RESPONSE {
    ASSERTION WebAuthNAssertion;
    const USER_ENTITY_INFORMATION* pUserInformation;
    DWORD dwNumberOfCredentials;
    LONG lUserSelected;
    DWORD cbLargeBlobKey; PBYTE pbLargeBlobKey;
    DWORD cbUnsignedExtensionOutputs; PBYTE pbUnsignedExtensionOutputs;
};

// ------------------------------------------------------------------ pluginauthenticator.idl
struct PLUGIN_OPERATION_REQUEST {
    HWND hWnd;
    GUID transactionId;
    DWORD cbRequestSignature; BYTE* pbRequestSignature;
    int requestType;                        // 1: CTAP2 CBOR
    DWORD cbEncodedRequest; BYTE* pbEncodedRequest;
};
struct PLUGIN_OPERATION_RESPONSE { DWORD cbEncodedResponse; BYTE* pbEncodedResponse; };   // CoTaskMemAlloc'ed
struct PLUGIN_CANCEL_OPERATION_REQUEST { GUID transactionId; DWORD cbRequestSignature; BYTE* pbRequestSignature; };
enum PLUGIN_LOCK_STATUS { PluginLocked = 0, PluginUnlocked };

// d26bcf6f-b54c-43ff-9f06-d5bf148625f7
constexpr GUID IID_IPluginAuthenticator = { 0xd26bcf6f, 0xb54c, 0x43ff, { 0x9f, 0x06, 0xd5, 0xbf, 0x14, 0x86, 0x25, 0xf7 } };
struct IPluginAuthenticator : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE MakeCredential(const PLUGIN_OPERATION_REQUEST* request, PLUGIN_OPERATION_RESPONSE* response) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetAssertion(const PLUGIN_OPERATION_REQUEST* request, PLUGIN_OPERATION_RESPONSE* response) = 0;
    virtual HRESULT STDMETHODCALLTYPE CancelOperation(const PLUGIN_CANCEL_OPERATION_REQUEST* request) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetLockStatus(PLUGIN_LOCK_STATUS* lockStatus) = 0;
};

// ------------------------------------------------------------------ the functions
struct Api {
    HRESULT (WINAPI* GetAuthenticatorState)(const CLSID*, AUTHENTICATOR_STATE*) = nullptr;
    HRESULT (WINAPI* AddAuthenticator)(const PLUGIN_ADD_AUTHENTICATOR_OPTIONS*, PLUGIN_ADD_AUTHENTICATOR_RESPONSE**) = nullptr;
    void (WINAPI* FreeAddAuthenticatorResponse)(PLUGIN_ADD_AUTHENTICATOR_RESPONSE*) = nullptr;
    HRESULT (WINAPI* RemoveAuthenticator)(const CLSID*) = nullptr;
    HRESULT (WINAPI* AddCredentials)(const CLSID*, DWORD, const PLUGIN_CREDENTIAL_DETAILS*) = nullptr;
    HRESULT (WINAPI* RemoveAllCredentials)(const CLSID*) = nullptr;
    HRESULT (WINAPI* PerformUserVerification)(const PLUGIN_USER_VERIFICATION_REQUEST*, DWORD*, PBYTE*) = nullptr;
    void (WINAPI* FreeUserVerificationResponse)(PBYTE) = nullptr;
    HRESULT (WINAPI* GetOperationSigningPublicKey)(const CLSID*, DWORD*, PBYTE*) = nullptr;
    void (WINAPI* FreePublicKeyResponse)(PBYTE) = nullptr;
    HRESULT (WINAPI* EncodeMakeCredentialResponse)(const CREDENTIAL_ATTESTATION*, DWORD*, BYTE**) = nullptr;
    HRESULT (WINAPI* DecodeMakeCredentialRequest)(DWORD, const BYTE*, CTAPCBOR_MAKE_CREDENTIAL_REQUEST**) = nullptr;
    void (WINAPI* FreeDecodedMakeCredentialRequest)(CTAPCBOR_MAKE_CREDENTIAL_REQUEST*) = nullptr;
    HRESULT (WINAPI* DecodeGetAssertionRequest)(DWORD, const BYTE*, CTAPCBOR_GET_ASSERTION_REQUEST**) = nullptr;
    void (WINAPI* FreeDecodedGetAssertionRequest)(CTAPCBOR_GET_ASSERTION_REQUEST*) = nullptr;
    HRESULT (WINAPI* EncodeGetAssertionResponse)(const CTAPCBOR_GET_ASSERTION_RESPONSE*, DWORD*, BYTE**) = nullptr;
    bool ok = false;                        // every one of them is there
};
// webauthn.dll's plugin functions (loaded once); ok false on Windows without them
const Api& load();

} // namespace wa
