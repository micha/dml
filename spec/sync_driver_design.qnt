// Finite M22 ordering model: one two-piece push, repository/CAS alternatives,
// one original ETag, one publication attempt and one local integration. Host IO
// and existing native manifest/operation/endpoint validity are assumptions.
// No crash durability, live transport or liveness claim.
module sync_driver_design {
  var phase: int
  var cas: bool
  var validated: bool
  var staged: int
  var attempted: bool
  var provisional: bool
  var unknown: bool
  var reaped: bool
  var ack: bool
  var integrated: bool
  var originalEtag: int
  var publicationEtag: int
  action init = {
    nondet mode = Set(false, true).oneOf()
    all { phase' = 0, cas' = mode, validated' = false, staged' = 0,
      attempted' = false, provisional' = false, unknown' = false,
      reaped' = false, ack' = false, integrated' = false,
      originalEtag' = 1, publicationEtag' = 0 }
  }
  action advance(p: int, v: bool, s: int, a: bool, reply: bool, u: bool,
      r: bool, acknowledged: bool, local: bool, etag: int): bool = all {
    phase' = p, cas' = cas, validated' = v, staged' = s, attempted' = a,
    provisional' = reply, unknown' = u, reaped' = r, ack' = acknowledged,
    integrated' = local, originalEtag' = originalEtag, publicationEtag' = etag }
  action step = any {
    all { phase == 0, advance(1, not(cas), 0, false, false, false, false, false, false, 0) },
    all { phase == 1, advance(2, true, 0, false, false, false, false, false, false, 0) },
    all { phase == 2, staged < 2,
      advance(2, validated, staged+1, false, false, false, false, false, false, 0) },
    all { phase == 2, staged == 2,
      advance(3, validated, staged, true, false, false, false, false, false, originalEtag) },
    all { phase == 3, advance(4, validated, staged, attempted, true, false, false, false, false, publicationEtag) },
    all { Set(0,1,2,3,4).contains(phase),
      advance(5, validated, staged, attempted, provisional, attempted, false, false, false, publicationEtag) },
    all { Set(4,5).contains(phase),
      advance(6, validated, staged, attempted, provisional, unknown, true, false, false, publicationEtag) },
    all { phase == 6,
      advance(7, validated, staged, attempted, provisional, unknown, reaped,
        provisional and not(unknown), false, publicationEtag) },
    all { phase == 7, ack,
      advance(8, validated, staged, attempted, provisional, unknown, reaped, ack, true, publicationEtag) },
    all { Set(7,8).contains(phase),
      advance(phase, validated, staged, attempted, provisional, unknown, reaped, ack, integrated, publicationEtag) }
  }
  val safety = all {
    not(cas) or staged == 0 or validated,
    not(attempted) or staged == 2,
    publicationEtag == 0 or publicationEtag == originalEtag,
    not(ack) or (attempted and provisional and reaped and not(unknown)),
    not(integrated) or ack,
    not(unknown) or (attempted and not(ack))
  }
}
