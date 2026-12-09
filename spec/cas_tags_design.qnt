// Finite M4 preimplementation design. One equal-named head/tag pair, absence or
// two roots, one retained head/tag receipt, one competing metadata writer, and
// one candidate. Exact profile/layout/capability and clean-close confirmation
// before upload is one compatibility bit;
// complete all-parent validation and strong immutable checksum/ETag semantics
// are assumed. A fresh tag requires ABSENT, including at the same tip. Receipt
// recovery binds the complete typed intent, not just operation ID or root.
// The second scenario independently checks explicit GC over three closures with
// a shared piece: every head, tag and retained receipt is a full closure root.
// GC assumes truthful quiescence after its final ETag check. No native codec,
// unbounded concurrency, check/delete-race protection, crash, ABA or liveness
// proof. Incorrect steps change actual mechanisms while expectations stay fixed.
module cas_tags_design {
  pure def closure(root: int): Set[int] =
    if (root == 1) Set(1, 4, 5) else if (root == 2) Set(2, 4, 6) else Set(3, 7)
  pure def reach(roots: Set[int]): Set[int] =
    roots.exclude(Set(0)).fold(Set(), (out, root) => out.union(closure(root)))

  var checked: bool
  var actualRefs: List[int]
  var expectedRefs: List[int]
  var actualReceipt: int
  var expectedReceipt: int
  var actualOk: bool
  var expectedOk: bool
  var actualUploads: bool
  var expectedUploads: bool
  var actualRemoved: Set[int]
  var expectedRemoved: Set[int]

  action init = all {
    checked' = false, actualRefs' = List(0, 0), expectedRefs' = List(0, 0),
    actualReceipt' = 0, expectedReceipt' = 0, actualOk' = false, expectedOk' = false,
    actualUploads' = false, expectedUploads' = false,
    actualRemoved' = Set(), expectedRemoved' = Set()
  }

  action publication(aliasKind: bool, overwriteTag: bool, aliasReceipt: bool,
                     partial: bool, lostCAS: bool, legacy: bool): bool = {
    nondet headTip = Set(0, 1, 2).oneOf()
    nondet tag = Set(0, 1, 2).oneOf()
    nondet root = Set(1, 2).oneOf()
    nondet kind = Set(0, 1).oneOf()
    nondet seen = Set(0, 1, 2).oneOf()
    nondet compatible = Set(false, true).oneOf()
    nondet valid = Set(false, true).oneOf()
    nondet rival = Set(false, true).oneOf()
    nondet savedKind = Set(0, 1, 2).oneOf() // absent, head, tag
    nondet exact = Set(false, true).oneOf() // saved name/root/guard/digests/target
    nondet fault = Set(false, true).oneOf()
    val before = List(headTip, tag)
    val selected = if (aliasKind) 0 else kind
    val historical = savedKind != 0
    val receiptMatch = savedKind == kind + 1 and exact
    val actualMatch = historical and exact and (aliasReceipt or savedKind == kind + 1)
    val guard = if (kind == 1) tag == 0 else headTip == seen
    val actualGuard = if (kind == 1) before[selected] == 0 or
      (overwriteTag and before[selected] == root) else before[selected] == seen
    val uploads = compatible and not(historical) and guard
    val actualCompatible = compatible or legacy
    val computedUploads = actualCompatible and not(historical) and actualGuard
    val publish = uploads and valid and not(rival) and not(fault)
    val actualPublish = computedUploads and valid and (not(rival) or lostCAS) and
      (not(fault) or partial)
    // An unrelated writer installs a distinct live root, represented by slot 2;
    // using a stale snapshot would erase it even if selected head/tag is absent.
    val live = before.append(if (rival) 3 else 0)
    val goldenRefs = if (publish) live.replaceAt(kind, root) else live
    val computedRefs = if (actualPublish) live.replaceAt(selected, root)
      .replaceAt(2, if (rival and lostCAS) 0 else live[2]) else live
    all {
      not(checked), checked' = true,
      expectedRefs' = goldenRefs, actualRefs' = computedRefs,
      expectedReceipt' = if (publish) kind + 1 else savedKind,
      actualReceipt' = if (actualPublish and not(fault)) kind + 1 else savedKind,
      expectedOk' = (compatible and ((historical and receiptMatch) or publish)),
      actualOk' = (actualCompatible and ((historical and actualMatch) or actualPublish)),
      expectedUploads' = uploads, actualUploads' = computedUploads,
      expectedRemoved' = Set(), actualRemoved' = Set()
    }
  }

  action collection(dropTags: bool, dropReceipts: bool, ignoreGuard: bool): bool = {
    nondet headTip = Set(0, 1, 2).oneOf()
    nondet tag = Set(0, 1, 2).oneOf()
    nondet receipt = Set(0, 1, 2).oneOf()
    nondet pruned = Set(false, true).oneOf()
    nondet stable = Set(false, true).oneOf()
    nondet quiescent = Set(false, true).oneOf()
    nondet exact = Set(false, true).oneOf()
    nondet valid = Set(false, true).oneOf()
    val retained = if (pruned) 0 else receipt
    val live = reach(Set(headTip, tag, retained))
    val actualLive = reach(Set(headTip, if (dropTags) 0 else tag,
      if (dropReceipts) 0 else retained))
    val allowed = stable and quiescent and exact and valid
    val actualAllowed = ignoreGuard or allowed
    val universe = Set(1, 2, 3, 4, 5, 6, 7)
    all {
      not(checked), checked' = true,
      expectedRefs' = List(headTip, tag), actualRefs' = List(headTip, tag),
      expectedReceipt' = retained, actualReceipt' = retained,
      expectedOk' = allowed, actualOk' = actualAllowed,
      expectedUploads' = false, actualUploads' = false,
      expectedRemoved' = if (allowed) universe.exclude(live) else Set(),
      actualRemoved' = if (actualAllowed) universe.exclude(actualLive) else Set()
    }
  }

  action step = any {
    publication(false, false, false, false, false, false),
    collection(false, false, false)
  }
  action badKindAlias = publication(true, false, false, false, false, false)
  action badTagOverwrite = publication(false, true, false, false, false, false)
  action badReceiptAlias = publication(false, false, true, false, false, false)
  action badPartialPublication = publication(false, false, false, true, false, false)
  action badLostCAS = publication(false, false, false, false, true, false)
  action badLegacyLayout = publication(false, false, false, false, false, true)
  action badDroppedTagPin = collection(true, false, false)
  action badDroppedReceiptPin = collection(false, true, false)
  action badUnguardedGC = collection(false, false, true)
  val safety = not(checked) or (actualRefs == expectedRefs and
    actualReceipt == expectedReceipt and actualOk == expectedOk and
    actualUploads == expectedUploads and actualRemoved == expectedRemoved)
}
