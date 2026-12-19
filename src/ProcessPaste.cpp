#include "stdafx.h"
#include "CP_Main.h"
#include "ProcessPaste.h"
#include "ClipIds.h"
#include <algorithm>
#include <memory>
#include <utility>
#include <vector>

#ifdef _DEBUG
#undef THIS_FILE
static char THIS_FILE[]=__FILE__;
#define new DEBUG_NEW
#endif

namespace
{
	bool IsChromiumWindowClass(HWND hWnd)
	{
		if (hWnd == NULL || !::IsWindow(hWnd))
		{
			return false;
		}

		TCHAR className[128] = {};
		if (::GetClassName(hWnd, className, _countof(className)) <= 0)
		{
			return false;
		}

		return _tcsncmp(className, _T("Chrome_WidgetWin_"), 17) == 0 ||
			_tcscmp(className, _T("Chrome_RenderWidgetHostHWND")) == 0;
	}

	bool IsChromiumTargetWindow(HWND activeWnd, HWND focusWnd)
	{
		if (IsChromiumWindowClass(activeWnd) || IsChromiumWindowClass(focusWnd))
		{
			return true;
		}

		if (activeWnd != NULL)
		{
			HWND rootWnd = ::GetAncestor(activeWnd, GA_ROOT);
			if (rootWnd != activeWnd && IsChromiumWindowClass(rootWnd))
			{
				return true;
			}
		}

		if (focusWnd != NULL)
		{
			HWND parentWnd = ::GetParent(focusWnd);
			if (parentWnd != NULL && IsChromiumWindowClass(parentWnd))
			{
				return true;
			}
		}

		return false;
	}
}

CProcessPaste::CProcessPaste()
{
	m_pOle = new COleClipSource;
	m_bSendPaste = true;
	m_bActivateTarget = true;
	m_pastedFromGroup = false;
}

CProcessPaste::~CProcessPaste()
{	
	delete m_pOle;
}

BOOL CProcessPaste::DoPaste()
{
	BOOL ret = FALSE;

	try
	{
		// When multi-pasting a mix of text and image/file clips, a single Ctrl+V
		// causes most apps (Telegram, WeChat, Discord, etc.) to consume only one format.
		// Always paste text first into the active input box, then paste images/files second
		// (pasting images first opens modals in apps like Telegram that eat subsequent Ctrl+V).
		if (m_bSendPaste &&
			m_pasteOptions.m_pPasteFormats == NULL &&
			!m_pasteOptions.LimitFormatsToText() &&
			!m_pasteOptions.m_pasteImagesHorizontal &&
			!m_pasteOptions.m_pasteImagesVertically &&
			GetClipIDs().GetSize() > 1)
		{
			CClipIDs& allIDs = GetClipIDs();
			INT_PTR totalCount = allIDs.GetSize();

			std::vector<int> textIDs;
			std::vector<int> mediaIDs;

			for (INT_PTR i = 0; i < totalCount; i++)
			{
				CClipTypes types;
				CClip::LoadTypes(allIDs[i], types);

				bool hasHDrop = false;
				bool hasText = false;
				bool hasImage = false;
				for (INT_PTR t = 0; t < types.GetSize(); t++)
				{
					CLIPFORMAT cf = types[t];
					if (cf == CF_HDROP)
					{
						hasHDrop = true;
					}
					else if (cf == CF_UNICODETEXT || cf == CF_TEXT)
					{
						hasText = true;
					}
					else if (cf == CF_DIB || cf == theApp.m_PNG_Format)
					{
						hasImage = true;
					}
				}

				bool isMedia = hasHDrop || (!hasText && hasImage);
				if (isMedia)
				{
					mediaIDs.push_back(allIDs[i]);
				}
				else
				{
					textIDs.push_back(allIDs[i]);
				}
			}

			HWND targetActive = m_bActivateTarget ? theApp.m_activeWnd.ActiveWnd() : ::GetForegroundWindow();
			HWND targetFocus = m_bActivateTarget ? theApp.m_activeWnd.FocusWnd() : NULL;
			if (targetActive == NULL)
			{
				targetActive = theApp.m_activeWnd.ActiveWnd();
			}

			// Chromium/Electron/WebView2 inputs typically consume only one image per
			// paste event from a multi-file CF_HDROP; split media clips into sequential
			// single-clip pastes for those targets while keeping single-shot CF_HDROP
			// for native desktop apps (Telegram, WeChat, Explorer, etc.).
			bool splitMediaPerClip = (mediaIDs.size() > 1) && IsChromiumTargetWindow(targetActive, targetFocus);
			bool needSequentialPaste = (!textIDs.empty() && !mediaIDs.empty()) || splitMediaPerClip;

			if (needSequentialPaste)
			{
				MarkAsPasted(m_pasteOptions.m_updateClipOrder);

				std::vector<std::vector<int>> batches;
				bool hasTextBatch = !textIDs.empty();
				if (hasTextBatch)
				{
					batches.push_back(std::move(textIDs));
				}

				if (!mediaIDs.empty())
				{
					if (splitMediaPerClip)
					{
						if (CGetSetOptions::m_bMultiPasteReverse)
						{
							std::reverse(mediaIDs.begin(), mediaIDs.end());
						}

						for (size_t i = 0; i < mediaIDs.size(); i++)
						{
							batches.push_back(std::vector<int>{ mediaIDs[i] });
						}
					}
					else
					{
						batches.push_back(std::move(mediaIDs));
					}
				}

				bool anyPasted = false;
				for (size_t b = 0; b < batches.size(); b++)
				{
					bool hasNextBatch = (b + 1 < batches.size());
					COleClipSource* pBatchOle = new COleClipSource();
					pBatchOle->m_pasteOptions = m_pasteOptions;
					for (size_t k = 0; k < batches[b].size(); k++)
					{
						pBatchOle->m_ClipIDs.Add(batches[b][k]);
					}

					std::shared_ptr<COleClipSource::RenderHandshakeState> handshake;
					if (hasNextBatch)
					{
						handshake = std::make_shared<COleClipSource::RenderHandshakeState>();
						pBatchOle->m_bDelayRenderForHandshake = true;
						pBatchOle->m_pRenderHandshake = handshake;
					}

					if (!pBatchOle->DoImmediateRender())
					{
						delete pBatchOle;
						continue;
					}

					pBatchOle->CacheGlobalData(theApp.m_cfIgnoreClipboard, NewGlobalP("Ignore", sizeof("Ignore")));
					pBatchOle->SetClipboard(); // OLE clipboard owns pBatchOle now
					if (!hasNextBatch)
					{
						COleDataSource::FlushClipboard();
					}
					theApp.PumpMessageEx();

					if (anyPasted)
					{
						Sleep(10);
						theApp.PumpMessageEx();
					}

					Log(StrF(_T("Sending sequential paste batch %d of %d to active window"), (int)(b + 1), (int)batches.size()));
					theApp.m_activeWnd.SendPaste(!anyPasted && m_bActivateTarget);
					anyPasted = true;

					if (hasNextBatch)
					{
						if (handshake)
						{
							handshake->armed = true;
							handshake->rendered = false;
							handshake->lastRenderTick = 0;
						}

						DWORD settleMs = (b == 0 && hasTextBatch) ? 60 : 35;
						DWORD waitStart = GetTickCount();
						while ((GetTickCount() - waitStart) < 350)
						{
							Sleep(5);
							theApp.PumpMessageEx();
							DWORD now = GetTickCount();
							if (handshake &&
								handshake->rendered &&
								(now - handshake->lastRenderTick) >= settleMs &&
								(now - waitStart) >= settleMs)
							{
								break;
							}
						}
						Log(StrF(_T("Sequential paste batch %d wait finished in %lu ms (rendered=%d)"),
							(int)(b + 1),
							(unsigned long)(GetTickCount() - waitStart),
							(handshake && handshake->rendered) ? 1 : 0));
					}
				}

				delete m_pOle;
				m_pOle = NULL;
				return anyPasted ? TRUE : FALSE;
			}
		}

		m_pOle->m_pasteOptions = m_pasteOptions;
		if (!m_pOle->DoImmediateRender())
		{
			return ret;
		}

		// MarkAsPasted() must be done first since it makes use of
		//  m_pOle->m_ClipIDs and m_pOle is inaccessible after
		//  SetClipboard is called.
		MarkAsPasted(m_pasteOptions.m_updateClipOrder);

		// Ignore the clipboard change that we will cause IF:
		// 1) we are pasting a single element, since the element is already
		//    in the db and its lDate was updated by MarkAsPasted().
		// OR
		// 2) we are pasting multiple, but CGetSetOptions::m_bSaveMultiPaste is false
		if (GetClipIDs().GetSize() == 1 || !CGetSetOptions::m_bSaveMultiPaste)
		{
			m_pOle->CacheGlobalData(theApp.m_cfIgnoreClipboard, NewGlobalP("Ignore", sizeof("Ignore")));
		}
		else
		{
			m_pOle->CacheGlobalData(theApp.m_cfDelaySavingData, NewGlobalP("Delay", sizeof("Delay")));
		}

		m_pOle->SetClipboard(); // m_pOle is now managed by the OLE clipboard

		if (m_bSendPaste)
		{
			Log(_T("Sending Paste to active window"));
			theApp.m_activeWnd.SendPaste(m_bActivateTarget);
		}
		else if (m_bActivateTarget)
		{
			Log(_T("Activating active window"));
			theApp.m_activeWnd.ActivateTarget();
		}

		ret = TRUE;
	
	}
	catch (CException *ex)
	{
		TCHAR szCause[255];
		ex->GetErrorMessage(szCause, 255);
		m_lastErrorMessage.Format(_T("Paste exception: %s"), szCause);
		Log(m_lastErrorMessage);
	}
	catch (...) 
	{
		m_lastErrorMessage = _T("Paste generic exception");
		Log(m_lastErrorMessage);
	}

	// The Clipboard now owns the allocated memory
	// and will delete this data object
	// when new data is put on the Clipboard
	m_pOle = NULL; // m_pOle should not be accessed past this point

	return ret;
}

BOOL CProcessPaste::DoDrag()
{
	BOOL ret = FALSE;
	try
	{
		m_pOle->m_pasteOptions = m_pasteOptions;
		m_pOle->DoDelayRender();
		DROPEFFECT de = m_pOle->DoDragDrop(DROPEFFECT_COPY);
		if (de != DROPEFFECT_NONE)
		{
			MarkAsPasted(m_pasteOptions.m_updateClipOrder);
			ret = TRUE;
		}		
	}
	catch (CException *ex)
	{
		TCHAR szCause[255];
		ex->GetErrorMessage(szCause, 255);
		m_lastErrorMessage.Format(_T("Drag drop exception: %s"), szCause);
		Log(m_lastErrorMessage);
	}
	catch (...)
	{
		m_lastErrorMessage = _T("Drag drop generic exception");
		Log(m_lastErrorMessage);
	}

	try
	{
		//from https://www.codeproject.com/Articles/886711/Drag-Drop-Images-and-Drop-Descriptions-for-MFC-App
		//You may have noted the InternalRelease() function call.This is required here to delete the object.While it is possible to use 
		//delete or create the object on the stack with Drag & Drop operations, it is not recommended to do so.
		m_pOle->InternalRelease();
	}
	catch (CException *ex)
	{
		TCHAR szCause[255];
		ex->GetErrorMessage(szCause, 255);
		m_lastErrorMessage.Format(_T("Drag drop exception 2: %s"), szCause);
		Log(m_lastErrorMessage);
	}
	catch (...)
	{
		m_lastErrorMessage = _T("Drag drop generic exception 2");
		Log(m_lastErrorMessage);
	}

	// The Clipboard now owns the allocated memory
	// and will delete this data object
	// when new data is put on the Clipboard
	m_pOle = NULL; // m_pOle should not be accessed past this point

	return ret;
}

void CProcessPaste::MarkAsPasted(bool updateClipOrder)
{
	Log(_T("start of MarkAsPasted"));

	CClipIDs& clips = GetClipIDs();
	
	CGetSetOptions::SetTripPasteCount(-1);
	CGetSetOptions::SetTotalPasteCount(-1);

	MarkAsPastedData* pData = new MarkAsPastedData();
	for (int i = 0; i < clips.GetCount(); i++)
	{
		pData->ids.Add(clips.ElementAt(i));
	}
	pData->pastedFromGroup = m_pastedFromGroup;
	pData->updateClipOrder = updateClipOrder;

	//Moved to a thread because when running from from U3 devices the write is time consuming
	AfxBeginThread(CProcessPaste::MarkAsPastedThread, (LPVOID)pData, THREAD_PRIORITY_LOWEST);

	Log(_T("End of MarkAsPasted"));
}

UINT CProcessPaste::MarkAsPastedThread(LPVOID pParam)
{
	DWORD startTick = GetTickCount();

	static CEvent UpdateTimeEvent(TRUE, TRUE, _T("Ditto_Update_Clip_Time"), NULL);
	UpdateTimeEvent.ResetEvent();

	Log(_T("Start of MarkAsPastedThread"));

	BOOL bRet = FALSE;
	int clipId = 0;

	try
	{
		int refreshFlags = 0;

		MarkAsPastedData* pData = (MarkAsPastedData*)pParam;
		if(pData)
		{
			int clipCount = (int)pData->ids.GetCount();

			if(CGetSetOptions::m_bUpdateTimeOnPaste && 
				pData->updateClipOrder)
			{
				for (int i = clipCount - 1; i >= 0; i--)
				{
					int id = pData->ids.ElementAt(i);
					try
					{
						if (pData->pastedFromGroup)
						{
							CppSQLite3Query q = theApp.m_db.execQuery(_T("SELECT clipGroupOrder FROM Main ORDER BY clipGroupOrder DESC LIMIT 1"));

							if (q.eof() == false)
							{
								double latestDate = q.getFloatField(_T("clipGroupOrder"));
								latestDate += 1;

								Log(StrF(_T("Setting clipId: %d, GroupOrder: %f"), id, latestDate));

								theApp.m_db.execDMLEx(_T("UPDATE Main SET clipGroupOrder = %f where lID = %d;"), latestDate, id);
							}
						}
						else
						{
							CppSQLite3Query q = theApp.m_db.execQuery(_T("SELECT clipOrder FROM Main ORDER BY clipOrder DESC LIMIT 1"));

							if (q.eof() == false)
							{
								double latestDate = q.getFloatField(_T("clipOrder"));
								latestDate += 1;

								Log(StrF(_T("Setting clipId: %d, order: %f"), id, latestDate));

								theApp.m_db.execDMLEx(_T("UPDATE Main SET clipOrder = %f where lID = %d;"), latestDate, id);
							}
						}
					}
					CATCH_SQLITE_EXCEPTION
				}
			}
			if (CGetSetOptions::m_refreshViewAfterPasting)  
			{
				refreshFlags |= UPDATE_AFTER_PASTE_SELECT_CLIP;
			}

			try
			{
				for (int i = 0; i < clipCount; i++)
				{
					int id = pData->ids.ElementAt(i);
					theApp.m_db.execDMLEx(_T("UPDATE Main SET lastPasteDate = %d where lID = %d;"), (int)CTime::GetCurrentTime().GetTime(), id);
				}
			}
			CATCH_SQLITE_EXCEPTION

			for (int i = 0; i < clipCount; i++)
			{
				int id = pData->ids.ElementAt(i);
				theApp.RefreshClipInUI(id, refreshFlags);
			}			

			delete pData;
			bRet = TRUE;
		}
	}
	CATCH_SQLITE_EXCEPTION

	Log(_T("End of MarkAsPastedThread"));

	DWORD endTick = GetTickCount();
	if((endTick-startTick) > 350)
		Log(StrF(_T("Paste Timing MarkAsPastedThread: %d, ClipId: %d"), endTick-startTick, clipId));

	UpdateTimeEvent.SetEvent();
	return bRet;
}
