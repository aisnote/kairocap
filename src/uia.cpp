#include "uia.h"

#include <ole2.h>  // COM 'interface' definitions, missing under WIN32_LEAN_AND_MEAN
#include <UIAutomation.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

namespace sc {
namespace {

const char* ControlTypeName(CONTROLTYPEID id) {
  switch (id) {
    case UIA_ButtonControlTypeId: return "button";
    case UIA_CalendarControlTypeId: return "calendar";
    case UIA_CheckBoxControlTypeId: return "checkbox";
    case UIA_ComboBoxControlTypeId: return "combobox";
    case UIA_EditControlTypeId: return "edit";
    case UIA_HyperlinkControlTypeId: return "hyperlink";
    case UIA_ImageControlTypeId: return "image";
    case UIA_ListItemControlTypeId: return "listitem";
    case UIA_ListControlTypeId: return "list";
    case UIA_MenuControlTypeId: return "menu";
    case UIA_MenuBarControlTypeId: return "menubar";
    case UIA_MenuItemControlTypeId: return "menuitem";
    case UIA_ProgressBarControlTypeId: return "progressbar";
    case UIA_RadioButtonControlTypeId: return "radiobutton";
    case UIA_ScrollBarControlTypeId: return "scrollbar";
    case UIA_SliderControlTypeId: return "slider";
    case UIA_SpinnerControlTypeId: return "spinner";
    case UIA_StatusBarControlTypeId: return "statusbar";
    case UIA_TabControlTypeId: return "tab";
    case UIA_TabItemControlTypeId: return "tabitem";
    case UIA_TextControlTypeId: return "text";
    case UIA_ToolBarControlTypeId: return "toolbar";
    case UIA_ToolTipControlTypeId: return "tooltip";
    case UIA_TreeControlTypeId: return "tree";
    case UIA_TreeItemControlTypeId: return "treeitem";
    case UIA_CustomControlTypeId: return "custom";
    case UIA_GroupControlTypeId: return "group";
    case UIA_ThumbControlTypeId: return "thumb";
    case UIA_DataGridControlTypeId: return "datagrid";
    case UIA_DataItemControlTypeId: return "dataitem";
    case UIA_DocumentControlTypeId: return "document";
    case UIA_SplitButtonControlTypeId: return "splitbutton";
    case UIA_WindowControlTypeId: return "window";
    case UIA_PaneControlTypeId: return "pane";
    case UIA_HeaderControlTypeId: return "header";
    case UIA_HeaderItemControlTypeId: return "headeritem";
    case UIA_TableControlTypeId: return "table";
    case UIA_TitleBarControlTypeId: return "titlebar";
    case UIA_SeparatorControlTypeId: return "separator";
    default: return "other";
  }
}

std::string Bstr(BSTR b) {
  std::string s = b ? ToUtf8(std::wstring(b, SysStringLen(b))) : std::string();
  SysFreeString(b);
  if (s.size() > 200) s.resize(200);  // names of documents can be huge
  return s;
}

std::string Describe(IUIAutomationElement* e) {
  BSTR name = nullptr, aid = nullptr, cls = nullptr;
  CONTROLTYPEID type = 0;
  RECT r = {};
  int pid = 0;
  e->get_CurrentName(&name);
  e->get_CurrentAutomationId(&aid);
  e->get_CurrentClassName(&cls);
  e->get_CurrentControlType(&type);
  e->get_CurrentBoundingRectangle(&r);
  e->get_CurrentProcessId(&pid);
  return JObj()
      .Str("name", Bstr(name))
      .Str("control_type", ControlTypeName(type))
      .Num("control_type_id", type)
      .Str("automation_id", Bstr(aid))
      .Str("class", Bstr(cls))
      .Raw("rect", RectJson(r))
      .Num("pid", pid)
      .Done();
}

}  // namespace

void UiaInspector::Start(UiaResultFn fn) {
  fn_ = std::move(fn);
  stop_ = false;
  thread_ = std::thread(&UiaInspector::Run, this);
}

void UiaInspector::Stop() {
  {
    std::lock_guard<std::mutex> l(m_);
    stop_ = true;
    q_.clear();
  }
  cv_.notify_all();
  if (thread_.joinable()) thread_.join();
}

void UiaInspector::QueryPoint(int64_t eventId, POINT pt, int64_t qpc) {
  std::lock_guard<std::mutex> l(m_);
  if (!thread_.joinable() || q_.size() >= 64) return;  // never let lookups pile up
  q_.push_back({false, eventId, pt, qpc});
  cv_.notify_one();
}

void UiaInspector::QueryFocus(int64_t qpc) {
  std::lock_guard<std::mutex> l(m_);
  if (!thread_.joinable() || q_.size() >= 64) return;
  q_.push_back({true, -1, {}, qpc});
  cv_.notify_one();
}

void UiaInspector::Run() {
  HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  ComPtr<IUIAutomation> uia;
  ComPtr<IUIAutomation2> uia2;
  if (SUCCEEDED(CoCreateInstance(__uuidof(CUIAutomation8), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia2)))) {
    uia2->put_ConnectionTimeout(1000);  // a hung application must not block us for long
    uia2->put_TransactionTimeout(1000);
    uia = uia2;
  } else {
    CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia));
  }
  ComPtr<IUIAutomationTreeWalker> walker;
  ComPtr<IUIAutomationElement> root;
  if (uia) {
    uia->get_ControlViewWalker(&walker);
    uia->GetRootElement(&root);
  }
  for (;;) {
    Job job;
    {
      std::unique_lock<std::mutex> l(m_);
      cv_.wait(l, [&] { return stop_ || !q_.empty(); });
      if (stop_) break;
      job = q_.front();
      q_.pop_front();
    }
    const int64_t t0 = QpcNow();
    JObj o;
    if (!job.focus) o.Num("event_id", job.eventId).Num("x", job.pt.x).Num("y", job.pt.y);
    ComPtr<IUIAutomationElement> el;
    HRESULT hr = E_FAIL;
    if (uia) hr = job.focus ? uia->GetFocusedElement(&el) : uia->ElementFromPoint(job.pt, &el);
    if (SUCCEEDED(hr) && el) {
      o.Raw("element", Describe(el.Get()));
      std::string anc = "[";
      ComPtr<IUIAutomationElement> cur = el;
      for (int depth = 0; depth < 2 && walker; ++depth) {
        ComPtr<IUIAutomationElement> parent;
        if (FAILED(walker->GetParentElement(cur.Get(), &parent)) || !parent) break;
        BOOL same = FALSE;
        if (root && SUCCEEDED(uia->CompareElements(parent.Get(), root.Get(), &same)) && same) break;
        if (depth) anc += ',';
        anc += Describe(parent.Get());
        cur = parent;
      }
      o.Raw("ancestors", anc + "]");
    } else {
      o.Str("error", "UI Automation lookup failed " + HexStr(static_cast<uint32_t>(hr)));
    }
    o.Num("lookup_ms", QpcToUs(QpcNow() - t0) / 1000);
    fn_(job.focus ? "focus" : "element", job.qpc, o.Done());
  }
  walker.Reset();
  root.Reset();
  uia.Reset();
  uia2.Reset();
  if (SUCCEEDED(co)) CoUninitialize();
}

}  // namespace sc
