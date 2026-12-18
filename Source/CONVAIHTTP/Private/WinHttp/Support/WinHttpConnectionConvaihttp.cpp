// Copyright Epic Games, Inc. All Rights Reserved.

#if WITH_WINHTTP

#include "WinHttp/Support/WinHttpConnectionConvaihttp.h"
#include "WinHttp/Support/WinHttpSession.h"
#include "WinHttp/Support/WinHttpErrorHelper.h"
#include "WinHttp/Support/WinHttpTypes.h"
#include "WinHttp/WinHttpConvaihttpManager.h"

#include "Convaihttp.h"
#include "GenericPlatform/ConvaihttpRequestPayload.h"
#include "Misc/ScopeLock.h"
#include "Misc/EngineVersionComparison.h"

#include "Windows/AllowWindowsPlatformTypes.h"
#include <errhandlingapi.h>

#define UE_WINHTTP_WRITE_BUFFER_BYTES (8*1024)
#define UE_WINHTTP_READ_BUFFER_BYTES (8*1024)

// UE 5.5 replaced the `bool bAllowShrinking` argument on TArray sizing methods
// with the `EAllowShrinking` enum. Keep older engines compiling with the bool.
#if UE_VERSION_OLDER_THAN(5, 5, 0)
	#define CONVAIHTTP_ALLOW_SHRINKING(bShrink) (bShrink)
#else
	#define CONVAIHTTP_ALLOW_SHRINKING(bShrink) ((bShrink) ? EAllowShrinking::Yes : EAllowShrinking::No)
#endif

void CALLBACK UE_WinHttpStatusConvaihttpCallback(HINTERNET hInternet, DWORD_PTR dwContext, DWORD dwInternetStatus, LPVOID lpvStatusInformation, DWORD dwStatusInformationLength)
{
	const EWinHttpCallbackStatus Status = static_cast<EWinHttpCallbackStatus>(dwInternetStatus);
	if (!CH_IsValidStatus(Status))
	{
		UE_LOG(LogWinConvaiHttp, Warning, TEXT("Received unknown WinHttp Status %lu"), dwInternetStatus);
		return;
	}

	// If there is a dwContext, this is a normal CONVAIHTTP request
	if (dwContext)
	{
		FCH_WinHttpConnectionConvaihttp* const RequestContext = reinterpret_cast<FCH_WinHttpConnectionConvaihttp*>(dwContext);
		RequestContext->HandleConvaihttpStatusCallback(hInternet, Status, lpvStatusInformation, dwStatusInformationLength);
	}
}

TSharedPtr<FCH_WinHttpConnectionConvaihttp, ESPMode::ThreadSafe> FCH_WinHttpConnectionConvaihttp::CreateConvaihttpConnection(
	FCH_WinHttpSession& InSession,
	const FString& InVerb,
	const FString& InUrl,
	const TMap<FString, FString>& InHeaders,
	const TSharedPtr<FCH_RequestPayload, ESPMode::ThreadSafe>& InPayload)
{
	if (!InSession.IsValid())
	{
		UE_LOG(LogWinConvaiHttp, Warning, TEXT("Attempted to create a WinHttp Request with no active session"));
		return nullptr;
	}

	if (InVerb.IsEmpty())
	{
		UE_LOG(LogWinConvaiHttp, Warning, TEXT("Attempted to create a WinHttp Request with an empty verb"));
		return nullptr;
	}
	
	if (InUrl.IsEmpty())
	{
		UE_LOG(LogWinConvaiHttp, Warning, TEXT("Attempted to create a WinHttp Request with an empty url"));
		return nullptr;
	}

	const bool bIsSecure = FGenericPlatformConvaihttp::IsSecureProtocol(InUrl).Get(false);
	if (!bIsSecure && InSession.AreOnlySecureConnectionsAllowed())
	{
		UE_LOG(LogWinConvaiHttp, Warning, TEXT("Attempted to create an insecure WinHttp Request which is disabled on this platform"));
		return nullptr;
	}

	const FString Domain = FGenericPlatformConvaihttp::GetUrlDomain(InUrl);
	if (Domain.IsEmpty())
	{
		UE_LOG(LogWinConvaiHttp, Warning, TEXT("Attempted to create a WinHttp Request with an unset domain"));
		return nullptr;
	}

	const FString PathAndQuery = FGenericPlatformConvaihttp::GetUrlPath(InUrl, true, false);
	if (PathAndQuery.IsEmpty())
	{
		UE_LOG(LogWinConvaiHttp, Warning, TEXT("Attempted to create a WinHttp Request with an unset path"));
		return nullptr;
	}
	
	TOptional<uint16> Port = FGenericPlatformConvaihttp::GetUrlPort(InUrl);
	TSharedRef<FCH_WinHttpConnectionConvaihttp, ESPMode::ThreadSafe> Result = MakeShareable(new FCH_WinHttpConnectionConvaihttp(InSession, InVerb, InUrl, bIsSecure, Domain, Port, PathAndQuery, InHeaders, InPayload));
	if (!Result->IsValid())
	{
		return nullptr;
	}

	return Result;
}

FCH_WinHttpConnectionConvaihttp::~FCH_WinHttpConnectionConvaihttp()
{
	UE_LOG(LogWinConvaiHttp, Verbose, TEXT("WinHttp Convaihttp[%p]: Destructing WinHttp request"), this);

	RequestHandle.Reset();
	ConnectionHandle.Reset();

	if (FCH_WinHttpConvaihttpManager* const ConvaihttpManager = FCH_WinHttpConvaihttpManager::GetManager())
	{
		ConvaihttpManager->ReleaseRequestResources(*this);
	}
}

bool FCH_WinHttpConnectionConvaihttp::IsValid() const
{
	FScopeLock ScopeLock(&SyncObject);
	return ConnectionHandle.IsValid() && RequestHandle.IsValid();
}

const FString& FCH_WinHttpConnectionConvaihttp::GetRequestUrl() const
{
	// No lock because this data is constant for the entire request
	return RequestUrl;
}

void* FCH_WinHttpConnectionConvaihttp::GetHandle()
{
	// No lock, as this is to be called while inside a callback (which gives us a lock)
	return RequestHandle.Get();
}

bool FCH_WinHttpConnectionConvaihttp::StartRequest()
{
	FScopeLock ScopeLock(&SyncObject);
	if (CurrentAction != EState::WaitToStart)
	{
		UE_LOG(LogWinConvaiHttp, Warning, TEXT("WinHttp Convaihttp[%p]: Attempted to start a request that has already started"), this);
		return false;
	}

	KeepAlive = StaticCastSharedRef<FCH_WinHttpConnectionConvaihttp>(AsShared());

	if (WinHttpSetStatusCallback(RequestHandle.Get(), UE_WinHttpStatusConvaihttpCallback, WINHTTP_CALLBACK_FLAG_ALL_NOTIFICATIONS, 0) == WINHTTP_INVALID_STATUS_CALLBACK)
	{
		const DWORD ErrorCode = GetLastError();
		FCH_WinHttpErrorHelper::LogWinConvaiHttpSetStatusCallbackFailure(ErrorCode);
		KeepAlive.Reset();
		return false;
	}

	// Setup our buffer
	if (Payload.IsValid())
	{
		const uint64 NumBytesToWriteNow = FMath::Min(static_cast<uint64>(UE_WINHTTP_WRITE_BUFFER_BYTES), Payload->GetContentLength());
		PayloadBuffer.SetNumUninitialized(NumBytesToWriteNow, CONVAIHTTP_ALLOW_SHRINKING(false));

		const uint64 BufferSize = Payload->FillOutputBuffer(PayloadBuffer, 0);
		PayloadBuffer.SetNumUninitialized(BufferSize, CONVAIHTTP_ALLOW_SHRINKING(false));
	}

	CurrentAction = EState::SendRequest;
	if (!SendRequest())
	{
		CurrentAction = EState::WaitToStart;

		if (!WinHttpSetStatusCallback(RequestHandle.Get(), nullptr, WINHTTP_CALLBACK_FLAG_ALL_NOTIFICATIONS, 0))
		{
			const DWORD ErrorCode = GetLastError();
			FCH_WinHttpErrorHelper::LogWinConvaiHttpSetStatusCallbackFailure(ErrorCode);
		}

		FinalState.Reset();
		KeepAlive.Reset();
		return false;
	}

	return true;
}

bool FCH_WinHttpConnectionConvaihttp::CancelRequest()
{
	FScopeLock ScopeLock(&SyncObject);

	if (bRequestCancelled)
	{
		UE_LOG(LogWinConvaiHttp, Verbose, TEXT("WinHttp Convaihttp[%p]: Attempting to cancel an already cancelling WinHttp Request"), this);
		return true;
	}
	
	if (FinalState.IsSet())
	{
		UE_LOG(LogWinConvaiHttp, Verbose, TEXT("WinHttp Convaihttp[%p]: Attempted to cancel finished WinHttp Request"), this);
		return false;
	}

	UE_LOG(LogWinConvaiHttp, Verbose, TEXT("WinHttp Convaihttp[%p]: Cancelling WinHttp Request"), this);
	bRequestCancelled = true;
	
	FinishRequest(EConvaihttpRequestStatus::Failed);
	return true;
}

bool FCH_WinHttpConnectionConvaihttp::IsComplete() const
{
	FScopeLock ScopeLock(&SyncObject);
	return FinalState.IsSet();
}

void FCH_WinHttpConnectionConvaihttp::PumpMessages()
{
	// Don't lock our object if we don't have any events ready (this is an optimization to skip locking on game thread every tick if there's no events waiting)
	if (!bHasPendingDelegate)
	{
		return;
	}

	// Reset our pending delegate flag now that we're entering the real loop
	bHasPendingDelegate = false;

	// A keep-alive object that will keep us alive in case we're killed in one of the callbacks
	TSharedRef<IWinHttpConnection, ESPMode::ThreadSafe> LocalKeepAlive(AsShared());

	FScopeLock ScopeLock(&SyncObject);

	if (bRequestCancelled)
	{
		return;
	}

	if (CurrentChunk.Num() > 0)
	{
		// This is safe because currently CurrentChunk is only accessed within 
		// a SyncObject critical section.
		BytesWrittenToGameThreadChunk += CurrentChunk.Num();
		if (GameThreadChunk.Num() == 0)
		{
			GameThreadChunk = MoveTemp(CurrentChunk);
		}
		else
		{
			GameThreadChunk.Append(CurrentChunk);
		}
		const uint64 ReserveChunkSize = ResponseContentLength >= BytesWrittenToGameThreadChunk 
			? (ResponseContentLength - BytesWrittenToGameThreadChunk) 
			: UE_WINHTTP_READ_BUFFER_BYTES;
		CurrentChunk.Reset(ReserveChunkSize);
	}

	// Process Data Transfer callbacks
	if (BytesToReportSent.IsSet() || BytesToReportReceived.IsSet())
	{
		const uint64 BytesSent = BytesToReportSent.Get(0);
		BytesToReportSent.Reset();

		const uint64 BytesReceived = BytesToReportReceived.Get(0);
		BytesToReportReceived.Reset();

		OnDataTransferredHandler.ExecuteIfBound(BytesSent, BytesReceived);
		if (bRequestCancelled)
		{
			// If we get canceled in our callback, don't send any more messages
			return;
		}
	}

	// Process New Header callbacks
	if (HeaderKeysToReportReceived.Num())
	{
		TArray64<FString> LocalHeadersToReport = MoveTemp(HeaderKeysToReportReceived);
		HeaderKeysToReportReceived.Reset();

		for (const FString& HeaderKey : LocalHeadersToReport)
		{
			OnHeaderReceivedHandler.ExecuteIfBound(HeaderKey, HeadersReceived.FindChecked(HeaderKey));
			if (bRequestCancelled)
			{
				// If we get canceled in our callback, don't send any more messages
				return;
			}
		}
	}

	// Send our completion callback if the request is now finished
	if (OnRequestCompleteHandler.IsBound() && FinalState.IsSet())
	{
		FCH_WinHttpConnectionConvaihttpOnRequestComplete LocalCompleteHandler = MoveTemp(OnRequestCompleteHandler);
		OnRequestCompleteHandler.Unbind();

		LocalCompleteHandler.ExecuteIfBound(FinalState.GetValue());
		if (bRequestCancelled)
		{
			// If we get canceled in our callback, don't send any more messages
			return;
		}
	}
}

void FCH_WinHttpConnectionConvaihttp::PumpStates()
{
	FScopeLock ScopeLock(&SyncObject);

	const int32 MaxStateChanges = 20;
	for (int32 NumStateChanges = 0; NumStateChanges < MaxStateChanges; ++NumStateChanges)
	{
		switch (CurrentAction)
		{
			case EState::WaitToStart:
			case EState::WaitForSendComplete:
			case EState::WaitForResponseHeaders:
			case EState::WaitForNextResponseBodyChunkSize:
			case EState::WaitForNextResponseBodyChunkData:
			case EState::Finished:
			{
				// We don't have anything to do but wait
				return;
			}

			case EState::SendRequest:
			{
				if (!SendRequest())
				{
					FinishRequest(EConvaihttpRequestStatus::Failed_ConnectionError);
					return;
				}
				continue;
			}

			case EState::SendAdditionalRequestBody:
			{
				check(HasRequestBodyToSend());
				if (!SendAdditionalRequestBody())
				{
					FinishRequest(EConvaihttpRequestStatus::Failed);
					return;
				}
				continue;
			}

			case EState::RequestResponse:
			{
				if (!RequestResponse())
				{
					FinishRequest(EConvaihttpRequestStatus::Failed);
					return;
				}
				continue;
			}

			case EState::ProcessResponseHeaders:
			{
				if (!ProcessResponseHeaders())
				{
					FinishRequest(EConvaihttpRequestStatus::Failed);
					return;
				}

				continue;
			}

			case EState::RequestNextResponseBodyChunkSize:
			{
				if (!RequestNextResponseBodyChunkSize())
				{
					FinishRequest(EConvaihttpRequestStatus::Failed);
					return;
				}
				continue;
			}

			case EState::RequestNextResponseBodyChunkData:
			{
				if (!RequestNextResponseBodyChunkData())
				{
					FinishRequest(EConvaihttpRequestStatus::Failed);
					return;
				}
				continue;
			}
		}

		checkNoEntry();
	}
}

void FCH_WinHttpConnectionConvaihttp::SetDataTransferredHandler(FCH_WinHttpConnectionConvaihttpOnDataTransferred&& Handler)
{
	FScopeLock ScopeLock(&SyncObject);
	if (CurrentAction != EState::WaitToStart)
	{
		UE_LOG(LogWinConvaiHttp, Verbose, TEXT("WinHttp Convaihttp[%p]: Attempting to set the Data Transfer handler on a request that has already started"), this);
		return;
	}

	OnDataTransferredHandler = MoveTemp(Handler);
}

void FCH_WinHttpConnectionConvaihttp::SetHeaderReceivedHandler(FCH_WinHttpConnectionConvaihttpOnHeaderReceived&& Handler)
{
	FScopeLock ScopeLock(&SyncObject);
	if (CurrentAction != EState::WaitToStart)
	{
		UE_LOG(LogWinConvaiHttp, Verbose, TEXT("WinHttp Convaihttp[%p]: Attempting to set the Header Received handler on a request that has already started"), this);
		return;
	}

	OnHeaderReceivedHandler = MoveTemp(Handler);
}

void FCH_WinHttpConnectionConvaihttp::SetRequestCompletedHandler(FCH_WinHttpConnectionConvaihttpOnRequestComplete&& Handler)
{
	FScopeLock ScopeLock(&SyncObject);
	if (CurrentAction != EState::WaitToStart)
	{
		UE_LOG(LogWinConvaiHttp, Verbose, TEXT("WinHttp Convaihttp[%p]: Attempting to set the Request Complete handler on a request that has already started"), this);
		return;
	}

	OnRequestCompleteHandler = MoveTemp(Handler);
}

FCH_WinHttpConnectionConvaihttp::FCH_WinHttpConnectionConvaihttp(
	FCH_WinHttpSession& InSession,
	const FString& InVerb,
	const FString& InUrl,
	const bool bInIsSecure,
	const FString& InDomain,
	const TOptional<uint16> InPort,
	const FString& InPathAndQuery,
	const TMap<FString, FString>& InHeaders,
	const TSharedPtr<FCH_RequestPayload, ESPMode::ThreadSafe>& InPayload)
	: RequestUrl(InUrl)
{
	const uint32 LogPort = InPort.Get(bInIsSecure ? 443 : 80);
	const uint64 LogPayloadSize = InPayload.IsValid() ? InPayload->GetContentLength() : 0;

	UE_LOG(LogWinConvaiHttp, Verbose, TEXT("WinHttp Convaihttp[%p]: Creating request. InVerb=[%s] bIsSecure=[%d] Domain=[%s] Port=[%u] Path=[%s] PaylodSize=[%llu]"), this, *InVerb, bInIsSecure, *InDomain, LogPort, *InPathAndQuery, LogPayloadSize);

	// Note: Microsoft say not to reuse Connection Handles for multiple requests, despite what the API would suggest!  Microsoft say the Session handle
	// is to be reused amongst requests with the same Security Protocol. If the same Session is used, backing sockets for connections will be reused
	// whenever possible.  td;dr: try to reuse session handles, never re-use connections/request handles!

	INTERNET_PORT InternetPort = InPort.Get(INTERNET_DEFAULT_PORT);
	ConnectionHandle = WinHttpConnect(InSession.Get(), TCHAR_TO_WCHAR(*InDomain), InternetPort, 0);
	if (!ConnectionHandle.IsValid())
	{
		const DWORD ErrorCode = GetLastError();
		FCH_WinHttpErrorHelper::LogWinConvaiHttpConnectFailure(ErrorCode);
		return;
	}

	const LPWSTR ConvaihttpVersion = NULL; // Setting to null defaults
	const LPWSTR RequestReferrer = WINHTTP_NO_REFERER;
	LPCWSTR* AcceptedMediaTypes = WINHTTP_DEFAULT_ACCEPT_TYPES;
	const DWORD Flags = bInIsSecure ? WINHTTP_FLAG_SECURE : 0;

	RequestHandle = WinHttpOpenRequest(ConnectionHandle.Get(), TCHAR_TO_WCHAR(*InVerb), TCHAR_TO_WCHAR(*InPathAndQuery), ConvaihttpVersion, RequestReferrer, AcceptedMediaTypes, Flags);
	if (!RequestHandle.IsValid())
	{
		const DWORD ErrorCode = GetLastError();
		FCH_WinHttpErrorHelper::LogWinConvaiHttpOpenRequestFailure(ErrorCode);
		ConnectionHandle.Reset();
		return;
	}

	if (InHeaders.Num() > 0)
	{
		if (!SetHeaders(InHeaders))
		{
			RequestHandle.Reset();
			ConnectionHandle.Reset();
			return;
		}
	}
	if (InPayload.IsValid())
	{
		if (!SetPayload(InPayload.ToSharedRef()))
		{
			RequestHandle.Reset();
			ConnectionHandle.Reset();
			return;
		}
	}
}

bool FCH_WinHttpConnectionConvaihttp::SetHeaders(const TMap<FString, FString>& Headers)
{
	if (Headers.Num() == 0)
	{
		return true;
	}

	FScopeLock ScopeLock(&SyncObject);
	if (CurrentAction != EState::WaitToStart)
	{
		UE_LOG(LogWinConvaiHttp, Warning, TEXT("WinHttp Convaihttp[%p]: Attempted to set headers on request that has already started"), this);
		return false;
	}

	// Validate headers
	for (const TPair<FString, FString>& HeaderPair : Headers)
	{
		if (HeaderPair.Key.IsEmpty())
		{
			UE_LOG(LogWinConvaiHttp, Warning, TEXT("WinHttp Convaihttp[%p]: Attempted to set empty header key"), this);
			return false;
		}
	}

	FString HeaderBuffer;

	const int32 NumCharsColonSpace = 2;
	for (const TPair<FString, FString>& HeaderPair : Headers)
	{
		if (HeaderPair.Key.IsEmpty())
		{
			continue;
		}

		const int32 StringSizeNeeded = HeaderPair.Key.Len() + NumCharsColonSpace + HeaderPair.Value.Len();
		HeaderBuffer.Reset(StringSizeNeeded);

		HeaderBuffer.Append(HeaderPair.Key);
		HeaderBuffer.AppendChar(TEXT(':'));
		HeaderBuffer.AppendChar(TEXT(' '));
		HeaderBuffer.Append(HeaderPair.Value);
		check(HeaderBuffer.Len() == StringSizeNeeded);
	
		const DWORD HeadersLength = HeaderBuffer.Len();
		const DWORD Flags = WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE;

		if (!WinHttpAddRequestHeaders(RequestHandle.Get(), TCHAR_TO_WCHAR(*HeaderBuffer), HeadersLength, Flags))
		{
			const DWORD ErrorCode = GetLastError();
			// ERROR_WINHTTP_HEADER_NOT_FOUND can be returned if `Value` is empty and the header does not exist.
			// The latest WinHttp implementation sees this as a request to delete the header. This is done because
			// according to the latest CONVAIHTTP1.1 RFC (7230) a blank header is not allowed.
			// Therefore, acknowleding the fact that a blank header was not added is valid.
			if (HeaderPair.Value.IsEmpty() && ErrorCode == ERROR_WINHTTP_HEADER_NOT_FOUND)
			{
				UE_LOG(LogWinConvaiHttp, Verbose, TEXT("WinHttp Convaihttp[%p]: Ignoring request to clear header as it was not set. HeaderKey=[%s]"), this, *HeaderPair.Key);
				continue;
			}

			FCH_WinHttpErrorHelper::LogWinConvaiHttpAddRequestHeadersFailure(ErrorCode);

			UE_LOG(LogWinConvaiHttp, Warning, TEXT("WinHttp Convaihttp[%p]: Failed to add header to request. Header=[%s]"), this, *HeaderBuffer);
			return false;
		}
	}

	return true;
}

bool FCH_WinHttpConnectionConvaihttp::SetHeader(const FString& Key, const FString& Value)
{
	if (Key.IsEmpty())
	{
		UE_LOG(LogWinConvaiHttp, Warning, TEXT("WinHttp Convaihttp[%p]: Attempted to set empty header key"), this);
		return false;
	}

	FScopeLock ScopeLock(&SyncObject);
	if (CurrentAction != EState::WaitToStart)
	{
		UE_LOG(LogWinConvaiHttp, Warning, TEXT("WinHttp Convaihttp[%p]: Attempted to set headers on request that has already started"), this);
		return false;
	}

	FString HeaderBuffer;

	const int32 NumCharsColonSpace = 2;

	const int32 StringSizeNeeded = Key.Len() + NumCharsColonSpace + Value.Len();
	HeaderBuffer.Reset(StringSizeNeeded);

	HeaderBuffer.Append(Key);
	HeaderBuffer.AppendChar(TEXT(':'));
	HeaderBuffer.AppendChar(TEXT(' '));
	HeaderBuffer.Append(Value);
	check(HeaderBuffer.Len() == StringSizeNeeded);

	const DWORD HeaderLength = HeaderBuffer.Len();
	const DWORD Flags = WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE;

	if (!WinHttpAddRequestHeaders(RequestHandle.Get(), TCHAR_TO_WCHAR(*HeaderBuffer), HeaderLength, Flags))
	{
		const DWORD ErrorCode = GetLastError();
		// ERROR_WINHTTP_HEADER_NOT_FOUND can be returned if `Value` is empty and the header does not exist.
		// The latest WinHttp implementation sees this as a request to delete the header. This is done because
		// according to the latest CONVAIHTTP1.1 RFC (7230) a blank header is not allowed.
		// Therefore, acknowleding the fact that a blank header was not added is valid.
		if (Value.IsEmpty() && ErrorCode == ERROR_WINHTTP_HEADER_NOT_FOUND)
		{
			UE_LOG(LogWinConvaiHttp, Verbose, TEXT("WinHttp Convaihttp[%p]: Ignoring request to clear header as it was not set. HeaderKey=[%s]"), this, *Key);
			return true;
		}

		FCH_WinHttpErrorHelper::LogWinConvaiHttpAddRequestHeadersFailure(ErrorCode);

		UE_LOG(LogWinConvaiHttp, Warning, TEXT("WinHttp Convaihttp[%p]: Failed to add header to request. Header=[%s]"), this, *HeaderBuffer);
		return false;
	}

	return true;
}

bool FCH_WinHttpConnectionConvaihttp::SetPayload(const TSharedRef<FCH_RequestPayload, ESPMode::ThreadSafe>& InPayload)
{
	FScopeLock ScopeLock(&SyncObject);
	if (CurrentAction != EState::WaitToStart)
	{
		UE_LOG(LogWinConvaiHttp, Warning, TEXT("WinHttp Convaihttp[%p]: Attempted to set playload for request that has already started"), this);
		return false;
	}

	Payload = InPayload;
	return true;
}

bool FCH_WinHttpConnectionConvaihttp::SendRequest()
{
	check(CurrentAction == EState::WaitToStart || CurrentAction == EState::SendRequest);
	const EState StateAtStart = CurrentAction;

	// Reset our sent bytes to 0
	NumBytesSuccessfullySent = 0;

	const LPCWSTR AdditionalHeaders = WINHTTP_NO_ADDITIONAL_HEADERS;
	const DWORD AdditionalHeaderCount = 0;
	const LPVOID DataToSendImmediately = (PayloadBuffer.Num() > 0) ? PayloadBuffer.GetData() : WINHTTP_NO_REQUEST_DATA;
	const DWORD DataToSendImmediatelyLength = PayloadBuffer.Num();
	const DWORD TotalDataLength = Payload.IsValid() ? Payload->GetContentLength() : 0;
	DWORD_PTR Context = reinterpret_cast<DWORD_PTR>(this);
	
	CurrentAction = EState::WaitForSendComplete;
	while (!WinHttpSendRequest(RequestHandle.Get(), AdditionalHeaders, AdditionalHeaderCount, DataToSendImmediately, DataToSendImmediatelyLength, TotalDataLength, Context))
	{
		const DWORD ErrorCode = GetLastError();
		FCH_WinHttpErrorHelper::LogWinConvaiHttpSendRequestFailure(ErrorCode);

		if (ErrorCode == ERROR_WINHTTP_RESEND_REQUEST && RequestHandle.IsValid())
		{
			// Resend the request if we didn't cancel it in a callback invoked by SendRequest.
			// If a request needs to be redirected, we need to call SendRequest again until it is not redirected
			continue;
		}

		CurrentAction = StateAtStart;
		return false;
	}

	// We are successful
	return true;
}

void FCH_WinHttpConnectionConvaihttp::IncrementSentByteCounts(const uint64 AmountSent)
{
	check(CurrentAction == EState::WaitForSendComplete);

	if (!BytesToReportSent.IsSet())
	{
		BytesToReportSent = AmountSent;
	}
	else
	{
		BytesToReportSent.GetValue() += AmountSent;
	}

	bHasPendingDelegate = true;

	NumBytesSuccessfullySent += AmountSent;
}

void FCH_WinHttpConnectionConvaihttp::IncrementReceivedByteCounts(const uint64 AmountReceived)
{
	check(CurrentAction == EState::WaitForNextResponseBodyChunkData);

	if (!BytesToReportReceived.IsSet())
	{
		BytesToReportReceived = AmountReceived;
	}
	else
	{
		BytesToReportReceived.GetValue() += AmountReceived;
	}

	bHasPendingDelegate = true;
}

bool FCH_WinHttpConnectionConvaihttp::HasRequestBodyToSend() const
{
	if (!Payload.IsValid())
	{
		return false;
	}

	return Payload->GetContentLength() > NumBytesSuccessfullySent;
}

bool FCH_WinHttpConnectionConvaihttp::SendAdditionalRequestBody()
{
	check(CurrentAction == EState::SendAdditionalRequestBody);
	check(HasRequestBodyToSend());
	check(Payload.IsValid());

	const uint64  TotalBytesLeftToWrite = Payload->GetContentLength() - NumBytesSuccessfullySent;
	check(TotalBytesLeftToWrite > 0);
	
	// Resize buffer to max amount of data we can write
	const uint64 OptimalAmountToWrite = FMath::Min(TotalBytesLeftToWrite, static_cast<uint64>(UE_WINHTTP_WRITE_BUFFER_BYTES));
	PayloadBuffer.SetNumUninitialized(OptimalAmountToWrite, CONVAIHTTP_ALLOW_SHRINKING(false));

	// Read data into our buffer if possible
	const SIZE_T  ActualDataSize = Payload->FillOutputBuffer(PayloadBuffer, NumBytesSuccessfullySent);
	if (ActualDataSize < 1)
	{
		// Set our buffer to be empty since we didn't write anything into it
		PayloadBuffer.Reset(0);
		return true;
	}

	// Resize our buffer based on how much was actually written to it
	PayloadBuffer.SetNumUninitialized(ActualDataSize, CONVAIHTTP_ALLOW_SHRINKING(false));

	UE_LOG(LogWinConvaiHttp, VeryVerbose, TEXT("WinHttp Convaihttp[%p]: Writing Data. NumBytes=[%lld] TotalBytesWritten=[%llu] TotalBytes=[%llu]"), this, static_cast<int64>(PayloadBuffer.Num()), static_cast<uint64>(NumBytesSuccessfullySent), static_cast<uint64>(Payload->GetContentLength()))

	CurrentAction = EState::WaitForSendComplete;
	if (!WinHttpWriteData(RequestHandle.Get(), PayloadBuffer.GetData(), PayloadBuffer.Num(), NULL))
	{
		const DWORD ErrorCode = GetLastError();
		FCH_WinHttpErrorHelper::LogWinConvaiHttpWriteDataFailure(ErrorCode);

		CurrentAction = EState::SendAdditionalRequestBody;
		return false;
	}

	return true;
}

bool FCH_WinHttpConnectionConvaihttp::RequestResponse()
{
	check(CurrentAction == EState::RequestResponse);
	check(!Payload.IsValid() || Payload->GetContentLength() == NumBytesSuccessfullySent);

	// Now that we have all of our content sent, we can receive our response
	CurrentAction = EState::WaitForResponseHeaders;
	if (!WinHttpReceiveResponse(RequestHandle.Get(), NULL))
	{
		// Log error
		const DWORD ErrorCode = GetLastError();
		FCH_WinHttpErrorHelper::LogWinConvaiHttpReceiveResponseFailure(ErrorCode);

		// Check for the error that asks us to resend the request
		if (ErrorCode == ERROR_WINHTTP_RESEND_REQUEST)
		{
			CurrentAction = EState::SendRequest;
			return SendRequest();
		}

		CurrentAction = EState::RequestResponse;
		return false;
	}

	return true;
}

bool FCH_WinHttpConnectionConvaihttp::ProcessResponseHeaders()
{
	check(CurrentAction == EState::ProcessResponseHeaders);

	// Read the size of buffer we'll need to store our headers
	DWORD InfoLevel = WINHTTP_QUERY_RAW_HEADERS;
	LPCWSTR HeaderName = WINHTTP_HEADER_NAME_BY_INDEX;
	LPVOID BufferDestination = WINHTTP_NO_OUTPUT_BUFFER;
	DWORD OutHeaderByteSize = 0u;
	LPDWORD OutHeaderIndex = WINHTTP_NO_HEADER_INDEX;

	// Call WinHttpQueryHeaders with a NO_OUTPUT_BUFFER to set OutHeaderByteSize to the correct value to store this response (we expect this call to return false)
	if (WinHttpQueryHeaders(RequestHandle.Get(), InfoLevel, HeaderName, BufferDestination, &OutHeaderByteSize, OutHeaderIndex))
	{
		// This should not return true (this code shouldn't happen), as passing WINHTTP_NO_OUTPUT_BUFFER is supposed to make the request fail
		return false;
	}

	// Make sure this error was the one we were expecting (insufficient space in our empty and null buffer)
	{
		const DWORD ErrorCode = GetLastError();
		if (ErrorCode != ERROR_INSUFFICIENT_BUFFER)
		{
			// We're expecting an insufficent buffer error, but this is a real error, so fail the request
			FCH_WinHttpErrorHelper::LogWinConvaiHttpQueryHeadersFailure(ErrorCode);
			return false;
		}
	}

	// Read our CONVAIHTTP headers now that we have the size of them as a string
	if (LIKELY(OutHeaderByteSize > 0u))
	{
		// Setup buffer to write headers into
		TArray64<wchar_t> AllHeadersBuffer;
		AllHeadersBuffer.SetNumUninitialized(OutHeaderByteSize / sizeof(wchar_t), CONVAIHTTP_ALLOW_SHRINKING(false));
		BufferDestination = AllHeadersBuffer.GetData();

		// Read headers into our buffer
		if (!WinHttpQueryHeaders(RequestHandle.Get(), InfoLevel, HeaderName, BufferDestination, &OutHeaderByteSize, OutHeaderIndex))
		{
			// Unexpected failure
			const DWORD ErrorCode = GetLastError();
			FCH_WinHttpErrorHelper::LogWinConvaiHttpQueryHeadersFailure(ErrorCode);
			return false;
		}

		// Parse the headers into Key and Value and save them in into our containers until we read an empty header (end of list)
		int32 ReadIndex = 0;
		while (const int32 StringLength = FCStringWide::Strlen(AllHeadersBuffer.GetData() + ReadIndex))
		{
			FWideStringView CompleteHeader(AllHeadersBuffer.GetData() + ReadIndex, StringLength + 1);
			ReadIndex += StringLength + 1;

			// This log is only safe because these headers are actually null-terminated!
			UE_LOG(LogWinConvaiHttp, VeryVerbose, TEXT("WinHttp Convaihttp[%p]: Received Header Header=[%ls]"), this, CompleteHeader.GetData());

			int32 OutIndex = INDEX_NONE;
			if (CompleteHeader.FindChar(L':', OutIndex))
			{
				FWideStringView HeaderKey(CompleteHeader.Left(OutIndex));
				FWideStringView HeaderValue(CompleteHeader.RightChop(OutIndex + 1));

				// Remove trailing NULL terminator from the view. Views should not contain the terminator or
				// the resulting string will end up double terminated.
				HeaderValue.RemoveSuffix(1);

				HeaderValue.TrimStartAndEndInline();

				HeadersReceived.Emplace(HeaderKey, HeaderValue);
				HeaderKeysToReportReceived.Emplace(HeaderKey);

				bHasPendingDelegate = true;
			}
		}
	}

	// Read our CONVAIHTTP status code now that we're done reading string headers
	{
		DWORD StatusCode = 0;
		InfoLevel = WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER;
		BufferDestination = &StatusCode;
		OutHeaderByteSize = sizeof(StatusCode);
		if (!WinHttpQueryHeaders(RequestHandle.Get(), InfoLevel, HeaderName, BufferDestination, &OutHeaderByteSize, OutHeaderIndex))
		{
			// Unexpected failure
			const DWORD ErrorCode = GetLastError();
			FCH_WinHttpErrorHelper::LogWinConvaiHttpQueryHeadersFailure(ErrorCode);
			return false;
		}
		ResponseCode = static_cast<EConvaihttpResponseCodes::Type>(StatusCode);
	}

	// Read our CONVAIHTTP content length now that we have our status code (if there is one)
	{
		DWORD ContentLength = 0;
		InfoLevel = WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER;
		BufferDestination = &ContentLength;
		OutHeaderByteSize = sizeof(ContentLength);
		if (WinHttpQueryHeaders(RequestHandle.Get(), InfoLevel, HeaderName, BufferDestination, &OutHeaderByteSize, OutHeaderIndex))
		{
			// It's ok if this fails, it just means we don't have a content-length header (such as when the response is chunk-encoded, for example)
			if (ContentLength > 0)
			{
				ResponseContentLength = ContentLength;
			}
		}
		CurrentChunk.Reserve(ResponseContentLength > 0 ? ResponseContentLength : UE_WINHTTP_READ_BUFFER_BYTES);
	}

	// Nothing above was async, so we can move to the next action state now
	CurrentAction = EState::RequestNextResponseBodyChunkSize;
	return true;
}

bool FCH_WinHttpConnectionConvaihttp::RequestNextResponseBodyChunkSize()
{
	check(CurrentAction == EState::RequestNextResponseBodyChunkSize);

	CurrentAction = EState::WaitForNextResponseBodyChunkSize;
	if (!WinHttpQueryDataAvailable(RequestHandle.Get(), NULL))
	{
		const DWORD ErrorCode = GetLastError();
		FCH_WinHttpErrorHelper::LogWinConvaiHttpQueryDataAvailableFailure(ErrorCode);
		
		CurrentAction = EState::RequestNextResponseBodyChunkSize;
		return false;
	}

	return true;
}

bool FCH_WinHttpConnectionConvaihttp::RequestNextResponseBodyChunkData()
{
	check(CurrentAction == EState::RequestNextResponseBodyChunkData);
	check(ResponseBytesAvailable.IsSet());

	const uint64 NumBytesAvailable = ResponseBytesAvailable.GetValue();
	ResponseBytesAvailable.Reset();

	if (NumBytesAvailable == 0)
	{
		// We're finished reading data
		UE_LOG(LogWinConvaiHttp, VeryVerbose, TEXT("WinHttp Convaihttp[%p]: Request Completed Successfully"), this);
		FinishRequest(EConvaihttpRequestStatus::Succeeded);
		return true;
	}

	uint64 ResponseBytesWritten = CurrentChunk.Num();
	CurrentChunk.AddUninitialized(NumBytesAvailable);

	CurrentAction = EState::WaitForNextResponseBodyChunkData;
	if (!WinHttpReadData(RequestHandle.Get(), CurrentChunk.GetData() + ResponseBytesWritten, NumBytesAvailable, NULL))
	{
		const DWORD ErrorCode = GetLastError();
		FCH_WinHttpErrorHelper::LogWinConvaiHttpReadDataFailure(ErrorCode);

		CurrentAction = EState::RequestNextResponseBodyChunkData;
		return false;
	}

	return true;

}

bool FCH_WinHttpConnectionConvaihttp::FinishRequest(const EConvaihttpRequestStatus::Type NewFinalState)
{
	// Make sure this state is a "final" state
	if (!EConvaihttpRequestStatus::IsFinished(NewFinalState))
	{
		return false;
	}
	// Make sure we didn't already finish this request
	if (FinalState.IsSet())
	{
		return false;
	}

	// Set our finished state
	FinalState = NewFinalState;

	// Set our state machine to being finished now that we're not processing
	CurrentAction = EState::Finished;

	// Log-level Log if successful, Warning if failure
	if (FinalState == EConvaihttpRequestStatus::Succeeded)
	{
		UE_LOG(LogWinConvaiHttp, Verbose, TEXT("WinHttp Convaihttp[%p]: Request Complete. State=[%s]"), this, EConvaihttpRequestStatus::ToString(FinalState.GetValue()));
	}
	else
	{
		UE_LOG(LogWinConvaiHttp, Warning, TEXT("WinHttp Convaihttp[%p]: Request Complete. State=[%s]"), this, EConvaihttpRequestStatus::ToString(FinalState.GetValue()));
	}

	// We have a pending action now that our final state is set
	bHasPendingDelegate = true;

	// Reset our handles (begins shutdown)
	RequestHandle.Reset();
	ConnectionHandle.Reset();
	return true;
}

void FCH_WinHttpConnectionConvaihttp::HandleConnectedToServer(const wchar_t* ServerIP)
{
	UE_LOG(LogWinConvaiHttp, VeryVerbose, TEXT("WinHttp Convaihttp[%p]: Callback Status=[CONNECTED_TO_SERVER] ServerIP=[%s]"), this, WCHAR_TO_TCHAR(ServerIP));
}

void FCH_WinHttpConnectionConvaihttp::HandleSendingRequest()
{
	UE_LOG(LogWinConvaiHttp, VeryVerbose, TEXT("WinHttp Convaihttp[%p]: Callback Status=[SENDING_REQUEST]"), this);
	
	FScopeLock ScopeLock(&SyncObject);

	if (FCH_WinHttpConvaihttpManager* ActiveManager = FCH_WinHttpConvaihttpManager::GetManager())
	{
		if (!ActiveManager->ValidateRequestCertificates(*this))
		{
			FinishRequest(EConvaihttpRequestStatus::Failed);
			return;
		}
	}
}

void FCH_WinHttpConnectionConvaihttp::HandleWriteComplete(const uint64 NumBytesSent)
{
	UE_LOG(LogWinConvaiHttp, VeryVerbose, TEXT("WinHttp Convaihttp[%p]: Callback Status=[WRITE_COMPLETE] NumBytesSent=[%llu]"), this, static_cast<uint64>(NumBytesSent));

	FScopeLock ScopeLock(&SyncObject);

	// If we're in a different state, an error probably happened or we were cancelled
	if (CurrentAction != EState::WaitForSendComplete)
	{
		return;
	}

	// Update data written stats
	IncrementSentByteCounts(NumBytesSent);

	// Update our state machine
	if (HasRequestBodyToSend())
	{
		// Tell the main thread to ask for more data
		CurrentAction = EState::SendAdditionalRequestBody;
	}
	else
	{
		// Tell the main thread to request the response
		CurrentAction = EState::RequestResponse;
	}
}

void FCH_WinHttpConnectionConvaihttp::HandleSendRequestComplete()
{
	UE_LOG(LogWinConvaiHttp, VeryVerbose, TEXT("WinHttp Convaihttp[%p]: Callback Status=[SEND_REQUEST_COMPLETE]"), this);

	FScopeLock ScopeLock(&SyncObject);
	
	// If we're in a different state, an error probably happened or we were cancelled
	if (CurrentAction != EState::WaitForSendComplete)
	{
		return;
	}

	// If we finished sending our request, we didn't have a connection error
	bConnectedToServer = true;

	// Update data written stats
	IncrementSentByteCounts(PayloadBuffer.Num());

	// Update our state machine
	if (HasRequestBodyToSend())
	{
		// Tell the main thread to ask for more data
		CurrentAction = EState::SendAdditionalRequestBody;
	}
	else
	{
		// Tell the main thread to request the response
		CurrentAction = EState::RequestResponse;
	}
}

void FCH_WinHttpConnectionConvaihttp::HandleHeadersAvailable()
{
	UE_LOG(LogWinConvaiHttp, VeryVerbose, TEXT("WinHttp Convaihttp[%p]: Callback Status=[HEADERS_AVAILABLE]"), this);

	FScopeLock ScopeLock(&SyncObject);

	if (!RequestHandle.IsValid())
	{
		// Request was probably cancelled, just stop here
		return;
	}

	if (ensure(CurrentAction == EState::WaitForResponseHeaders))
	{
		CurrentAction = EState::ProcessResponseHeaders;
	}

	// The fact we received a headers available message indicates request success, so we don't need the payload data anymore
	ReleasePayloadData();
}

void FCH_WinHttpConnectionConvaihttp::HandleDataAvailable(const uint64 NumBytesAvailable)
{
	UE_LOG(LogWinConvaiHttp, VeryVerbose, TEXT("WinHttp Convaihttp[%p]: Callback Status=[DATA_AVAILABLE] NumBytesAvailable=[%llu]"), this, static_cast<uint64>(NumBytesAvailable));

	FScopeLock ScopeLock(&SyncObject);

	if (CurrentAction != EState::WaitForNextResponseBodyChunkSize)
	{
		return;
	}

	ResponseBytesAvailable = NumBytesAvailable;
	CurrentAction = EState::RequestNextResponseBodyChunkData;
}

void FCH_WinHttpConnectionConvaihttp::HandleReadComplete(const uint64 NumBytesRead)
{
	UE_LOG(LogWinConvaiHttp, VeryVerbose, TEXT("WinHttp Convaihttp[%p]: Callback Status=[READ_COMPLETE] NumBytesRead=[%llu]"), this, static_cast<uint64>(NumBytesRead));

	FScopeLock ScopeLock(&SyncObject);
	
	if (CurrentAction != EState::WaitForNextResponseBodyChunkData)
	{
		return;
	}

	IncrementReceivedByteCounts(NumBytesRead);

	CurrentAction = EState::RequestNextResponseBodyChunkSize;
}

namespace
{
	static bool IsErrorCodeAConnectionError(const uint32 ErrorCode)
	{
		switch (ErrorCode)
		{
		case ERROR_WINHTTP_NAME_NOT_RESOLVED:
		case ERROR_WINHTTP_CANNOT_CONNECT:
		case ERROR_WINHTTP_TIMEOUT:
			return true;
		}

		return false;
	}
}

void FCH_WinHttpConnectionConvaihttp::HandleRequestError(const uint32 ErrorApiId, const uint32 ErrorCode)
{
	UE_LOG(LogWinConvaiHttp, Warning, TEXT("WinHttp Convaihttp[%p]: Callback Status=[REQUEST_ERROR] ErrorCode=[0x%0.8X]"), this, ErrorCode);

	FScopeLock ScopeLock(&SyncObject);

	if (!RequestHandle.IsValid())
	{
		// Request was probably cancelled, just stop here
		return;
	}

	switch (ErrorApiId)
	{
	case API_RECEIVE_RESPONSE:
		FCH_WinHttpErrorHelper::LogWinConvaiHttpReceiveResponseFailure(ErrorCode);
		break;
	case API_QUERY_DATA_AVAILABLE:
		FCH_WinHttpErrorHelper::LogWinConvaiHttpQueryDataAvailableFailure(ErrorCode);
		break;
	case API_READ_DATA:
		FCH_WinHttpErrorHelper::LogWinConvaiHttpReadDataFailure(ErrorCode);
		break;
	case API_WRITE_DATA:
		FCH_WinHttpErrorHelper::LogWinConvaiHttpWriteDataFailure(ErrorCode);
		break;
	case API_SEND_REQUEST:
		FCH_WinHttpErrorHelper::LogWinConvaiHttpSendRequestFailure(ErrorCode);
		break;
	case API_GET_PROXY_FOR_URL:
		// We don't call this function so this shouldn't happen, but here for completions sake
		UE_LOG(LogWinConvaiHttp, Error, TEXT("GetProxyForUrl failed with error code 0x%0.8X"), ErrorCode);
		break;
	default:
		UE_LOG(LogWinConvaiHttp, Error, TEXT("Unknown API (%u) failed with error code 0x%0.8X"), ErrorApiId, ErrorCode);
		break;
	}

	if (!FinalState.IsSet())
	{
		if (!bConnectedToServer && IsErrorCodeAConnectionError(ErrorCode))
		{
			FinishRequest(EConvaihttpRequestStatus::Failed_ConnectionError);
		}
		else
		{
			FinishRequest(EConvaihttpRequestStatus::Failed);
		}
	}

	// If the request was cancelled, we can release the payload memory
	if (ErrorCode == ERROR_WINHTTP_OPERATION_CANCELLED)
	{
		ReleasePayloadData();
	}
}

void FCH_WinHttpConnectionConvaihttp::HandleHandleClosing()
{
	UE_LOG(LogWinConvaiHttp, VeryVerbose, TEXT("WinHttp Convaihttp[%p]: Callback Status=[HANDLE_CLOSING]"), this);

	// If we are closing the request handle, we can release the payload memory
	ReleasePayloadData();

	KeepAlive.Reset();
}

void FCH_WinHttpConnectionConvaihttp::HandleConvaihttpStatusCallback(HINTERNET ResourceHandle, EWinHttpCallbackStatus Status, void* StatusInformation, uint32 StatusInformationLength)
{
	// Prevent the request from dying while we're any callback
	TSharedPtr<FCH_WinHttpConnectionConvaihttp, ESPMode::ThreadSafe> LocalKeepAlive = KeepAlive;

	switch (Status)
	{
		case EWinHttpCallbackStatus::ConnectedToServer:
		{
			check(StatusInformationLength > 0);
			check(StatusInformation != nullptr);

			const wchar_t* const ServerIPString = static_cast<const wchar_t*>(StatusInformation);
			HandleConnectedToServer(ServerIPString);
			return;
		}
		case EWinHttpCallbackStatus::SendingRequest:
		{
			HandleSendingRequest();
			return;
		}
		case EWinHttpCallbackStatus::SendRequestComplete:
		{
			HandleSendRequestComplete();
			return;
		}
		case EWinHttpCallbackStatus::WriteComplete:
		{
			check(StatusInformationLength == sizeof(DWORD));
			check(StatusInformation != nullptr);
			const DWORD NumBytesSent = *static_cast<DWORD*>(StatusInformation);
			HandleWriteComplete(NumBytesSent);
			return;
		}
		case EWinHttpCallbackStatus::HeadersAvailable:
		{
			HandleHeadersAvailable();
			return;
		}
		case EWinHttpCallbackStatus::DataAvailable:
		{
			check(StatusInformationLength == sizeof(DWORD));
			check(StatusInformation != nullptr);
			const DWORD NumBytesAvailable = *static_cast<DWORD*>(StatusInformation);
			HandleDataAvailable(NumBytesAvailable);
			return;
		}
		case EWinHttpCallbackStatus::ReadComplete:
		{
			const DWORD NumBytesRead = StatusInformationLength;
			HandleReadComplete(NumBytesRead);
			return;
		}
		case EWinHttpCallbackStatus::RequestError:
		{
			check(StatusInformation != nullptr);
			const WINHTTP_ASYNC_RESULT* const AsyncResult = static_cast<WINHTTP_ASYNC_RESULT*>(StatusInformation);

			const DWORD ErrorApiId = AsyncResult->dwResult;
			const DWORD ErrorCode = AsyncResult->dwError;

			HandleRequestError(ErrorApiId, ErrorCode);
			return;
		}
		case EWinHttpCallbackStatus::HandleClosing:
		{
			HandleHandleClosing();
			// We don't exist anymore now, don't access anything here
			return;
		}

		/// Below are for logging only and aren't specifically handled by us
		
		case EWinHttpCallbackStatus::ResolvingName:
		{
			check(StatusInformationLength > 0);
			check(StatusInformation != nullptr);

			const wchar_t* const ServerName = static_cast<const wchar_t*>(StatusInformation);
			UE_LOG(LogWinConvaiHttp, VeryVerbose, TEXT("WinHttp Convaihttp[%p]: Callback Status=[%s] ServerName=[%s]"), this, CH_LexToString(Status), WCHAR_TO_TCHAR(ServerName));
			return;
		}
		case EWinHttpCallbackStatus::NameResolved:
		{
			check(StatusInformationLength > 0);
			check(StatusInformation != nullptr);

			const wchar_t* const ServerIPString = static_cast<const wchar_t*>(StatusInformation);
			UE_LOG(LogWinConvaiHttp, VeryVerbose, TEXT("WinHttp Convaihttp[%p]: Callback Status=[%s] ServerIP=[%s]"), this, CH_LexToString(Status), WCHAR_TO_TCHAR(ServerIPString));
			return;
		}
		case EWinHttpCallbackStatus::RequestSent:
		{
			check(StatusInformationLength == sizeof(DWORD));
			check(StatusInformation != nullptr);
			const DWORD NumBytesSent = *static_cast<DWORD*>(StatusInformation);
			UE_LOG(LogWinConvaiHttp, Verbose, TEXT("WinHttp Convaihttp[%p]: Callback Status=[REQUEST_SENT] NumBytesSent=[%d]"), this, static_cast<int32>(NumBytesSent));
			return;
		}
		case EWinHttpCallbackStatus::ConnectingToServer:
		case EWinHttpCallbackStatus::ReceivingResponse:
		case EWinHttpCallbackStatus::ResponseReceived:
		case EWinHttpCallbackStatus::ClosingConnection:
		case EWinHttpCallbackStatus::ConnectionClosed:
		case EWinHttpCallbackStatus::HandleCreated:
		case EWinHttpCallbackStatus::DetectingProxy:
		case EWinHttpCallbackStatus::Redirect:
		case EWinHttpCallbackStatus::IntermediateResponse:
		case EWinHttpCallbackStatus::SecureFailure:
		case EWinHttpCallbackStatus::GetProxyForUrlComplete:
		case EWinHttpCallbackStatus::CloseComplete:
		case EWinHttpCallbackStatus::ShutdownComplete:
		case EWinHttpCallbackStatus::SettingsWriteComplete:
		case EWinHttpCallbackStatus::SettingsReadComplete:
			UE_LOG(LogWinConvaiHttp, VeryVerbose, TEXT("WinHttp Convaihttp[%p]: Callback Status=[%s]"), this, CH_LexToString(Status));
			return;
	}

	checkNoEntry();
}

void FCH_WinHttpConnectionConvaihttp::ReleasePayloadData()
{
	// We don't need our payload data anymore, release the memory
	PayloadBuffer.Empty();
	Payload.Reset();
}

#include "Windows/HideWindowsPlatformTypes.h"

#endif // WITH_WINHTTP
