#include "stdafx.h"
#include "WeaselTSF.h"
#include "EditSession.h"
#include "ResponseParser.h"
#include "CandidateList.h"

/* Start Composition */
class CStartCompositionEditSession : public CEditSession {
 public:
  CStartCompositionEditSession(com_ptr<WeaselTSF> pTextService,
                               com_ptr<ITfContext> pContext,
                               BOOL fCUASWorkaroundEnabled)
      : CEditSession(pTextService, pContext) {
    _fCUASWorkaroundEnabled = fCUASWorkaroundEnabled;
  }

  /* ITfEditSession */
  STDMETHODIMP DoEditSession(TfEditCookie ec);

 private:
  BOOL _fCUASWorkaroundEnabled;
};

STDMETHODIMP CStartCompositionEditSession::DoEditSession(TfEditCookie ec) {
  HRESULT hr = E_FAIL;
  com_ptr<ITfInsertAtSelection> pInsertAtSelection;
  com_ptr<ITfRange> pRangeComposition;
  if (_pContext->QueryInterface(IID_ITfInsertAtSelection,
                                (LPVOID*)&pInsertAtSelection) != S_OK)
    return hr;
  if (pInsertAtSelection->InsertTextAtSelection(ec, TF_IAS_QUERYONLY, NULL, 0,
                                                &pRangeComposition) != S_OK)
    return hr;

  com_ptr<ITfContextComposition> pContextComposition;
  com_ptr<ITfComposition> pComposition;
  if (_pContext->QueryInterface(IID_ITfContextComposition,
                                (LPVOID*)&pContextComposition) != S_OK)
    return hr;
  if ((pContextComposition->StartComposition(
           ec, pRangeComposition, _pTextService, &pComposition) == S_OK) &&
      (pComposition != NULL)) {
    _pTextService->_SetComposition(pComposition);

    /* set selection */
    TF_SELECTION tfSelection;
    pRangeComposition->Collapse(ec, TF_ANCHOR_END);
    tfSelection.range = pRangeComposition;
    tfSelection.style.ase = TF_AE_NONE;
    tfSelection.style.fInterimChar = FALSE;
    _pContext->SetSelection(ec, 1, &tfSelection);

    // The old composition's range is still visible while its asynchronous
    // end session is pending. Position only after the new composition has
    // actually been created, not from the response handler's stale range.
    _pTextService->_UpdateCompositionWindow(_pContext);
  }

  return hr;
}

void WeaselTSF::_StartComposition(com_ptr<ITfContext> pContext,
                                  BOOL fCUASWorkaroundEnabled) {
  com_ptr<CStartCompositionEditSession> pStartCompositionEditSession;
  pStartCompositionEditSession.Attach(
      new CStartCompositionEditSession(this, pContext, fCUASWorkaroundEnabled));
  _cand->StartUI();
  if (pStartCompositionEditSession != nullptr) {
    HRESULT hr;
    pContext->RequestEditSession(_tfClientId, pStartCompositionEditSession,
                                 TF_ES_ASYNCDONTCARE | TF_ES_READWRITE, &hr);
  }
}

/* End Composition */
class CEndCompositionEditSession : public CEditSession {
 public:
  CEndCompositionEditSession(com_ptr<WeaselTSF> pTextService,
                             com_ptr<ITfContext> pContext,
                             com_ptr<ITfComposition> pComposition,
                             BOOL clear = TRUE)
      : CEditSession(pTextService, pContext), _clear(clear) {
    _pComposition = pComposition;
  }

  /* ITfEditSession */
  STDMETHODIMP DoEditSession(TfEditCookie ec);

 private:
  com_ptr<ITfComposition> _pComposition;
  BOOL _clear;
};

STDMETHODIMP CEndCompositionEditSession::DoEditSession(TfEditCookie ec) {
  /* Clear the dummy text we set before, if any. */
  if (_pComposition == nullptr)
    return S_OK;
  // Avoid null pointer dereference
  if (!_pTextService || !_pContext)
    return S_OK;

  _pTextService->_ClearCompositionDisplayAttributes(ec, _pContext);

  com_ptr<ITfRange> pCompositionRange;
  if (_clear && _pComposition->GetRange(&pCompositionRange) == S_OK)
    pCompositionRange->SetText(ec, 0, L"", 0);

  // Drop ownership before EndComposition(). Some applications notify
  // OnCompositionTerminated synchronously while the old composition ends.
  // Keeping it as the current composition makes that normal notification
  // look like an external abort and can clear a new Rime composition during
  // auto-commit.
  if (_pTextService && _pTextService->_IsCurrentComposition(_pComposition))
    _pTextService->_FinalizeComposition();
  _pComposition->EndComposition(ec);
  return S_OK;
}

void WeaselTSF::_EndComposition(com_ptr<ITfContext> pContext,
                                BOOL clear,
                                BOOL endUI) {
  CEndCompositionEditSession* pEditSession;
  HRESULT hr;
  com_ptr<ITfComposition> pComposition = _pComposition;

  if (endUI) {
    _cand->EndUI();
    // The next composition must resolve the fallback anchor again. A commit
    // that immediately starts a replacement composition must not: the caret may
    // not be available at that moment and the window would jump.
    _hasFallbackInputPos = false;
  }
  if ((pEditSession = new CEndCompositionEditSession(
           this, pContext, pComposition, clear)) != NULL) {
    pContext->RequestEditSession(_tfClientId, pEditSession,
                                 TF_ES_ASYNCDONTCARE | TF_ES_READWRITE, &hr);
    pEditSession->Release();
  }
}

/* Get Text Extent */
class CGetTextExtentEditSession : public CEditSession {
 public:
  CGetTextExtentEditSession(com_ptr<WeaselTSF> pTextService,
                            com_ptr<ITfContext> pContext,
                            com_ptr<ITfContextView> pContextView,
                            com_ptr<ITfComposition> pComposition,
                            bool enhancedPosition)
      : CEditSession(pTextService, pContext) {
    _pContextView = pContextView;
    _pComposition = pComposition;
    _enhancedPosition = enhancedPosition;
  }

  /* ITfEditSession */
  STDMETHODIMP DoEditSession(TfEditCookie ec);

 private:
  com_ptr<ITfContextView> _pContextView;
  com_ptr<ITfComposition> _pComposition;
  bool _enhancedPosition;
};

STDMETHODIMP CGetTextExtentEditSession::DoEditSession(TfEditCookie ec) {
  RECT rc;
  BOOL fClipped;
  BOOL positioned = FALSE;

  // Report the extent of one range as the candidate position. Returns false
  // when the host cannot provide a usable rectangle for it.
  const auto try_range = [&](ITfRange* pRange) -> bool {
    if (pRange == nullptr)
      return false;
    if (_pContextView->GetTextExt(ec, pRange, &rc, &fClipped) != S_OK)
      return false;
    if (rc.left == 0 && rc.top == 0)
      return false;
    // get the foreground window pos and check if rc from GetTextExt is out of
    // window
    if (_enhancedPosition) {
      HWND hwnd = GetForegroundWindow();
      RECT rcForegroundWindow;
      ::GetWindowRect(hwnd, &rcForegroundWindow);

      if (rc.left < rcForegroundWindow.left ||
          rc.left > rcForegroundWindow.right ||
          rc.top < rcForegroundWindow.top ||
          rc.top > rcForegroundWindow.bottom) {
        POINT pt;
        bool hasCaret = ::GetCaretPos(&pt);
        int offsetx = rcForegroundWindow.left - rc.left + (hasCaret ? pt.x : 0);
        int offsety = rcForegroundWindow.top - rc.top + (hasCaret ? pt.y : 0);
        rc.left += offsetx;
        rc.right += offsetx;
        rc.top += offsety;
        rc.bottom += offsety;
      }
    }
    _pTextService->_SetCompositionPosition(rc);
    return true;
  };

  // Both ranges are owned references: GetRange()/GetSelection() add a ref.
  com_ptr<ITfRange> pCompositionRange;
  ITfRange* pRawCompositionRange = nullptr;
  if (_pComposition != nullptr &&
      _pComposition->GetRange(&pRawCompositionRange) == S_OK &&
      pRawCompositionRange != nullptr) {
    pCompositionRange.Attach(pRawCompositionRange);
    pCompositionRange->Collapse(ec, TF_ANCHOR_START);
  }
  // A host may implement neither ITfInsertAtSelection nor GetTextExt for the
  // composition range, but still report the caret range; that is a usable
  // anchor too, so probe the selection independently.
  com_ptr<ITfRange> pSelectionRange;
  TF_SELECTION selection = {};
  ULONG nSelection = 0;
  if (_pContext->GetSelection(ec, TF_DEFAULT_SELECTION, 1, &selection,
                              &nSelection) == S_OK &&
      selection.range != nullptr)
    pSelectionRange.Attach(selection.range);

  if (pCompositionRange != nullptr)
    positioned = try_range(pCompositionRange);
  // note: selection.range is an empty range at the caret.
  if (!positioned && pSelectionRange != nullptr &&
      pSelectionRange != pCompositionRange)
    positioned = try_range(pSelectionRange);

  if (!positioned) {
    // Games and other non-TSF-aware hosts often never provide a usable text
    // extent. The candidate UI is published from the composition position, so
    // without a fallback the window would never show up at all.
    _pTextService->_PublishUIWithFallbackPosition(_pContextView);
  }
  return S_OK;
}

/* Composition Window Handling */
BOOL WeaselTSF::_UpdateCompositionWindow(com_ptr<ITfContext> pContext) {
  com_ptr<ITfContextView> pContextView;
  if (pContext->GetActiveView(&pContextView) != S_OK)
    return FALSE;
  com_ptr<CGetTextExtentEditSession> pEditSession;
  pEditSession.Attach(
      new CGetTextExtentEditSession(this, pContext, pContextView, _pComposition,
                                    _cand->style().enhanced_position));
  if (pEditSession == NULL) {
    return FALSE;
  }
  HRESULT hr;
  pContext->RequestEditSession(_tfClientId, pEditSession,
                               TF_ES_ASYNCDONTCARE | TF_ES_READ, &hr);
  return SUCCEEDED(hr);
}

void WeaselTSF::_SetCompositionPosition(const RECT& rc, bool synthetic) {
  /* Test if rect is valid.
   * If it is invalid during CUAS test, we need to apply CUAS workaround.
   * A synthetic rect says nothing about the host, so leave the test pending. */
  if (!_fCUASWorkaroundTested && !synthetic) {
    _fCUASWorkaroundTested = TRUE;
    if (rc.top == rc.bottom) {
      _fCUASWorkaroundEnabled = TRUE;
      return;
    }
  }
  m_client.UpdateInputPosition(rc);
  _cand->UpdateInputPosition(rc);
  _FlushPendingUI();
}

void WeaselTSF::_FlushPendingUI() {
  if (!_hasPendingUI || !_pendingUIContext)
    return;
  auto context = std::move(_pendingUIContext);
  auto status = _pendingUIStatus;
  _hasPendingUI = false;
  _UpdateUI(*context, status);
}

// Callers that cannot obtain a caret rectangle from the host (games do not
// implement ITfContextView::GetTextExt) still need the candidate window to be
// published. Only used when the user forces the candidate window; otherwise a
// host without a text extent is assumed to draw its own candidate list.
void WeaselTSF::_PublishUIWithFallbackPosition(ITfContextView* pContextView) {
  if (!_cand || !_cand->style().force_show_candidate_window)
    return;
  RECT rc = {};
  if (_GetFallbackInputPosition(pContextView, &rc))
    _SetCompositionPosition(rc, /*synthetic=*/true);
  else
    _FlushPendingUI();
}

namespace {
// Inset of the window anchor from the edges of the host view, so the fallback
// window is not glued to the very border of the application.
constexpr int kWindowAnchorInset = 16;
// Height of the synthetic caret rect; the rect must not be degenerate.
constexpr int kFallbackRectHeight = 16;

// Keep the anchor on the monitor it belongs to. The panel clamps again against
// its own size, but the raw rect is also handed to the server UI and to the
// fullscreen layouts, which must not receive an off-screen point.
void ClampToWorkArea(POINT* pPoint) {
  if (pPoint == nullptr)
    return;
  HMONITOR hMonitor = MonitorFromPoint(*pPoint, MONITOR_DEFAULTTONEAREST);
  MONITORINFO info = {0};
  info.cbSize = sizeof(MONITORINFO);
  if (hMonitor == nullptr || !GetMonitorInfo(hMonitor, &info))
    return;
  if (pPoint->x < info.rcWork.left)
    pPoint->x = info.rcWork.left;
  if (pPoint->x > info.rcWork.right)
    pPoint->x = info.rcWork.right;
  if (pPoint->y < info.rcWork.top)
    pPoint->y = info.rcWork.top;
  if (pPoint->y > info.rcWork.bottom)
    pPoint->y = info.rcWork.bottom;
}
}  // namespace

bool WeaselTSF::_GetFallbackInputPosition(ITfContextView* pContextView,
                                          RECT* pRect) {
  if (pRect == nullptr)
    return false;

  const weasel::UIStyle::FallbackPositionType policy =
      _cand ? _cand->style().fallback_candidate_position
            : weasel::UIStyle::FALLBACK_POSITION_CARET;
  // Resolve the anchor only once per composition. Recomputing it on every
  // keystroke made the window follow the mouse and creep down the screen.
  // The anchor settings may change while composing, so resolve again then.
  const bool settings_changed =
      _hasFallbackInputPos && policy != _fallbackPolicy;
  if (!_hasFallbackInputPos || settings_changed) {
    com_ptr<ITfContextView> context_view;
    if (pContextView == nullptr && _pEditSessionContext != nullptr &&
        SUCCEEDED(_pEditSessionContext->GetActiveView(&context_view)))
      pContextView = context_view;

    HWND hwnd = nullptr;
    if (pContextView != nullptr)
      pContextView->GetWnd(&hwnd);
    if (hwnd == nullptr)
      hwnd = ::GetFocus();

    // The view rectangle is the anchor that keeps the candidate window
    // attached to the host when nothing else is known. Hosts that paint their
    // own text field often still report it.
    RECT viewRect = {};
    bool hasViewRect = false;
    if (pContextView != nullptr &&
        SUCCEEDED(pContextView->GetScreenExt(&viewRect)) &&
        !IsRectEmpty(&viewRect))
      hasViewRect = true;
    if (!hasViewRect && hwnd != nullptr && ::GetWindowRect(hwnd, &viewRect) &&
        !IsRectEmpty(&viewRect))
      hasViewRect = true;

    POINT pt = {0, 0};
    bool found = false;

    // Bottom-left corner of the host view. Used by FALLBACK_POSITION_WINDOW and
    // as the fallback when the host has no caret to report.
    const auto anchor_to_view = [&]() {
      if (!hasViewRect)
        return false;
      pt.x = viewRect.left + kWindowAnchorInset;
      pt.y = viewRect.bottom - kWindowAnchorInset;
      return true;
    };

    if (policy == weasel::UIStyle::FALLBACK_POSITION_WINDOW) {
      found = anchor_to_view();
    } else {
      // GetCaretPos() only reports the caret of the calling thread, while
      // hosts that take IME input through a hidden edit control often let
      // another thread own it: ask that thread's GUI info for the caret.
      const auto try_caret_of_thread = [&](DWORD thread_id) -> bool {
        if (thread_id == 0)
          return false;
        GUITHREADINFO gui_info = {0};
        gui_info.cbSize = sizeof(GUITHREADINFO);
        if (!::GetGUIThreadInfo(thread_id, &gui_info) ||
            gui_info.hwndCaret == nullptr || IsRectEmpty(&gui_info.rcCaret))
          return false;
        // rcCaret is in client coordinates of the window owning the caret.
        POINT caret = {gui_info.rcCaret.left, gui_info.rcCaret.bottom};
        if (!::ClientToScreen(gui_info.hwndCaret, &caret))
          return false;
        pt = caret;
        return true;
      };
      DWORD host_thread = 0;
      if (hwnd != nullptr)
        host_thread = ::GetWindowThreadProcessId(hwnd, nullptr);
      found = try_caret_of_thread(host_thread) ||
              try_caret_of_thread(::GetCurrentThreadId());
      if (!found) {
        // No caret at all (games and other hosts that draw their own text
        // field): stay inside the host view instead of following the mouse,
        // whose position has nothing to do with the input box.
        found = anchor_to_view();
      }
    }

    // Remember the settings the anchor was resolved with, even when the host
    // reported nothing: retrying on every keystroke would move the window
    // around while the caret is not available yet.
    _fallbackPolicy = policy;

    if (found) {
      ClampToWorkArea(&pt);
      _fallbackInputPos = pt;
      _hasFallbackInputPos = true;
    } else if (!_hasFallbackInputPos) {
      return false;
    }
    // Otherwise keep the previously resolved anchor: a transient failure must
    // not drop or move the candidate window.
  }

  pRect->left = _fallbackInputPos.x;
  pRect->right = _fallbackInputPos.x;
  pRect->top = _fallbackInputPos.y;
  pRect->bottom = _fallbackInputPos.y + kFallbackRectHeight;
  return true;
}

/* Inline Preedit */
class CInlinePreeditEditSession : public CEditSession {
 public:
  CInlinePreeditEditSession(com_ptr<WeaselTSF> pTextService,
                            com_ptr<ITfContext> pContext,
                            com_ptr<ITfComposition> pComposition,
                            const std::shared_ptr<weasel::Context> context)
      : CEditSession(pTextService, pContext),
        _pComposition(pComposition),
        _context(context) {}

  /* ITfEditSession */
  STDMETHODIMP DoEditSession(TfEditCookie ec);

 private:
  com_ptr<ITfComposition> _pComposition;
  const std::shared_ptr<weasel::Context> _context;
};

STDMETHODIMP CInlinePreeditEditSession::DoEditSession(TfEditCookie ec) {
  std::wstring preedit = _context->preedit.str;

  com_ptr<ITfRange> pRangeComposition;
  if (_pComposition == nullptr)
    return E_FAIL;
  if ((_pComposition->GetRange(&pRangeComposition)) != S_OK)
    return E_FAIL;

  if ((pRangeComposition->SetText(ec, 0, preedit.c_str(),
                                  static_cast<LONG>(preedit.length()))) != S_OK)
    return E_FAIL;

  /* TODO: Check the availability and correctness of these values */
  int sel_cursor = -1;
  for (size_t i = 0; i < _context->preedit.attributes.size(); i++) {
    if (_context->preedit.attributes.at(i).type == weasel::HIGHLIGHTED) {
      sel_cursor = _context->preedit.attributes.at(i).range.cursor;
      break;
    }
  }

  _pTextService->_SetCompositionDisplayAttributes(ec, _pContext,
                                                  pRangeComposition);

  /* Set caret */
  LONG cch;
  TF_SELECTION tfSelection;
  if (sel_cursor < 0) {
    pRangeComposition->Collapse(ec, TF_ANCHOR_END);
  } else {
    pRangeComposition->Collapse(ec, TF_ANCHOR_START);
    pRangeComposition->ShiftStart(ec, sel_cursor, &cch, NULL);
  }
  tfSelection.range = pRangeComposition;
  tfSelection.style.ase = TF_AE_NONE;
  tfSelection.style.fInterimChar = FALSE;
  _pContext->SetSelection(ec, 1, &tfSelection);

  return S_OK;
}

BOOL WeaselTSF::_ShowInlinePreedit(
    com_ptr<ITfContext> pContext,
    const std::shared_ptr<weasel::Context> context) {
  com_ptr<CInlinePreeditEditSession> pEditSession;
  pEditSession.Attach(
      new CInlinePreeditEditSession(this, pContext, _pComposition, context));
  if (pEditSession != NULL) {
    HRESULT hr;
    pContext->RequestEditSession(_tfClientId, pEditSession,
                                 TF_ES_ASYNCDONTCARE | TF_ES_READWRITE, &hr);
  }
  return TRUE;
}

/* Update Composition */
class CInsertTextEditSession : public CEditSession {
 public:
  CInsertTextEditSession(com_ptr<WeaselTSF> pTextService,
                         com_ptr<ITfContext> pContext,
                         com_ptr<ITfComposition> pComposition,
                         const std::wstring& text)
      : CEditSession(pTextService, pContext),
        _text(text),
        _pComposition(pComposition) {}

  /* ITfEditSession */
  STDMETHODIMP DoEditSession(TfEditCookie ec);

 private:
  std::wstring _text;
  com_ptr<ITfComposition> _pComposition;
};

STDMETHODIMP CInsertTextEditSession::DoEditSession(TfEditCookie ec) {
  com_ptr<ITfRange> pRange;
  TF_SELECTION tfSelection;
  HRESULT hRet = S_OK;

  if (_pComposition == nullptr)
    return E_FAIL;
  if (FAILED(_pComposition->GetRange(&pRange)))
    return E_FAIL;

  if (FAILED(pRange->SetText(ec, 0, _text.c_str(),
                             static_cast<LONG>(_text.length()))))
    return E_FAIL;

  /* update the selection to an insertion point just past the inserted text. */
  pRange->Collapse(ec, TF_ANCHOR_END);

  tfSelection.range = pRange;
  tfSelection.style.ase = TF_AE_NONE;
  tfSelection.style.fInterimChar = FALSE;

  _pContext->SetSelection(ec, 1, &tfSelection);

  return hRet;
}

BOOL WeaselTSF::_InsertText(com_ptr<ITfContext> pContext,
                            const std::wstring& text) {
  CInsertTextEditSession* pEditSession;
  HRESULT hr;

  if ((pEditSession = new CInsertTextEditSession(this, pContext, _pComposition,
                                                 text)) != NULL) {
    pContext->RequestEditSession(_tfClientId, pEditSession,
                                 TF_ES_ASYNCDONTCARE | TF_ES_READWRITE, &hr);
    pEditSession->Release();
  }

  return TRUE;
}

void WeaselTSF::_UpdateComposition(com_ptr<ITfContext> pContext) {
  HRESULT hr;

  _pEditSessionContext = pContext;

  _pEditSessionContext->RequestEditSession(
      _tfClientId, this, TF_ES_ASYNCDONTCARE | TF_ES_READWRITE, &hr);
  _async_edit = !!(hr == TF_S_ASYNC);
}

/* Composition State */
STDMETHODIMP WeaselTSF::OnCompositionTerminated(TfEditCookie ecWrite,
                                                ITfComposition* pComposition) {
  // NOTE:
  // This will be called when an edit session ended up with an empty composition
  // string, Even if it is closed normally. Silly M$.

  // EndComposition() may generate this callback for the composition we just
  // closed. Only an active, matching composition is an external termination.
  if (!_IsCurrentComposition(pComposition))
    return S_OK;

  // A host may terminate the empty TSF composition used for a non-inline
  // preedit. Keep Rime's composing state; the next key will create a fresh
  // TSF composition. Only an inactive Rime session should be aborted here.
  if (_status.composing) {
    _FinalizeComposition();
    return S_OK;
  }

  _AbortComposition();
  return S_OK;
}

void WeaselTSF::_AbortComposition(bool clear) {
  m_client.ClearComposition();
  if (_IsComposing()) {
    _EndComposition(_pEditSessionContext, clear);
  } else {
    // The host may terminate the TSF composition before focus-loss cleanup.
    // End the candidate UI even when the composition pointer is already gone.
    _cand->EndUI();
  }
  _hasFallbackInputPos = false;
  _committed = TRUE;
  _cand->Destroy();
}

void WeaselTSF::_FinalizeComposition() {
  _pComposition = nullptr;
}

void WeaselTSF::_SetComposition(com_ptr<ITfComposition> pComposition) {
  _pComposition = pComposition;
}

BOOL WeaselTSF::_IsComposing() {
  return _pComposition != NULL;
}

BOOL WeaselTSF::_IsCurrentComposition(ITfComposition* pComposition) {
  return _pComposition != nullptr && _pComposition == pComposition;
}
