# frozen_string_literal: true
# typed: true

# Specialization of Union for the common case of the union of two simple types.
#
# This covers e.g. T.nilable(SomeModule), T.any(Integer, Float), and T::Boolean.
class T::Private::Types::SimplePairUnion < T::Types::Union
  class DuplicateType < RuntimeError; end

  # @param type_a [T::Types::Simple]
  # @param type_b [T::Types::Simple]
  def initialize(type_a, type_b)
    # Both args are always T::Types::Simple, so identical raw modules are exactly
    # the duplicates we need to reject; this avoids a name-based `==`.
    raw_a = type_a.raw_type
    raw_b = type_b.raw_type
    if raw_a.equal?(raw_b)
      raise DuplicateType.new("#{type_a} == #{type_b}")
    end

    @raw_a = raw_a
    @raw_b = raw_b
  end

  # Mirrors the generic Union walk (t1.types.all? { |m| m.subtype_of?(t2) })
  # for the common case where every member is Simple, without rebuilding the
  # member Simple instances or re-entering subtype_of? per member.
  def subtype_of_simple?(t2)
    raw = t2.raw_type
    !!((@raw_a <= raw) && (@raw_b <= raw))
  end

  # Mirrors the generic Union walk (t2.types.any? { |m| t1.subtype_of?(m) })
  # for the common case where every member is Simple.
  def supertype_of_simple?(t1)
    raw = t1.raw_type
    !!((raw <= @raw_a) || (raw <= @raw_b))
  end

  # @override Union
  def recursively_valid?(obj)
    obj.is_a?(@raw_a) || obj.is_a?(@raw_b)
  end

  # @override Union
  def valid?(obj)
    obj.is_a?(@raw_a) || obj.is_a?(@raw_b)
  end

  # @override Union
  def types
    # We reconstruct the simple types rather than just storing them because
    # (1) this is normally not a hot path and (2) we want to keep the instance
    # variable count <= 3 so that we can fit in a 40 byte heap entry along
    # with object headers.
    @types ||= [
      T::Types::Simple::Private::Pool.type_for_module(@raw_a),
      T::Types::Simple::Private::Pool.type_for_module(@raw_b),
    ]
  end

  # overrides Union
  def unwrap_nilable
    # Derive the answer from the `@types` pair instead of caching it in a
    # dedicated instance variable: a 4th ivar would push us past the 3-ivar /
    # 40-byte budget noted above. `@types || types` reads the memo directly on
    # the hot path, only paying the `types` builder on the first call.
    # `to_nilable` always builds `SimplePairUnion.new(self, NIL_TYPE)`, so the
    # nil member is `@raw_b` on the common path; check it first.
    if @raw_b.equal?(NilClass)
      (@types || types)[0]
    elsif @raw_a.equal?(NilClass)
      (@types || types)[1]
    end
  end
end
