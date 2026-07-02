# frozen_string_literal: true
# typed: true

module T::Types
  class TypedHash < TypedEnumerable
    def underlying_class
      Hash
    end

    def initialize(keys:, values:)
      @inner_keys = keys
      @inner_values = values
    end

    # Technically we don't need this, but it is a nice api
    def keys
      @keys ||= T::Utils.coerce(@inner_keys)
    end

    # Technically we don't need this, but it is a nice api
    def values
      @values ||= T::Utils.coerce(@inner_values)
    end

    def type
      @type ||= T::Utils.coerce([keys, values])
    end

    # overrides Base
    def name
      "T::Hash[#{keys.name}, #{values.name}]"
    end

    # Snapshot of keys'/values' raw module, when each is a plain Simple type (whose
    # recursively_valid? is exactly `obj.is_a?(raw_type)`), so recursively_valid? below
    # can skip two method dispatches per entry. `false` when inapplicable. instance_of?
    # (not is_a?) excludes Simple subclasses that override valid?/recursively_valid?.
    # Mirrors Union's @member_modules snapshot (union.rb).
    private def key_raw_type
      raw = @key_raw_type
      return raw unless raw.nil?
      k = keys
      @key_raw_type = k.instance_of?(Simple) ? k.raw_type : false
    end

    private def value_raw_type
      raw = @value_raw_type
      return raw unless raw.nil?
      v = values
      @value_raw_type = v.instance_of?(Simple) ? v.raw_type : false
    end

    # overrides TypedEnumerable
    #
    # Also forces key_raw_type/value_raw_type, for the same reason TypedEnumerable's
    # build_type forces element_raw_type: instances that get frozen right after
    # construction (e.g. TypedHash::Untyped::Private::INSTANCE) can't lazily set an
    # ivar later.
    def build_type
      super
      key_raw_type
      value_raw_type
      nil
    end

    # overrides Base
    #
    # Walks keys/values directly rather than going through TypedEnumerable's generic
    # Hash branch, which would reconstruct a FixedArray from [keys, values] and
    # destructure it on every call.
    def recursively_valid?(obj)
      return false unless obj.is_a?(Hash)
      key_raw = key_raw_type
      value_raw = value_raw_type
      if key_raw && value_raw
        obj.each_pair do |key, val|
          # Some objects (I'm looking at you Rack::Utils::HeaderHash) don't
          # iterate over a [key, value] array, so we can't just use the type.recursively_valid?(v)
          return false if !key.is_a?(key_raw) || !val.is_a?(value_raw)
        end
      else
        key_type = keys
        value_type = values
        obj.each_pair do |key, val|
          return false if !key_type.recursively_valid?(key) || !value_type.recursively_valid?(val)
        end
      end
      true
    end

    # overrides Base
    def valid?(obj)
      obj.is_a?(Hash)
    end

    def new(...)
      Hash.new(...)
    end

    class Untyped < TypedHash
      def initialize
        # Use the INSTANCE constant directly (rather than `T.untyped`) so this
        # can be built at load time, mirroring TypedArray::Untyped.
        super(keys: T::Types::Untyped::Private::INSTANCE, values: T::Types::Untyped::Private::INSTANCE)
      end

      def valid?(obj)
        obj.is_a?(Hash)
      end

      def freeze
        build_type # force lazy initialization before freezing the object
        super
      end

      module Private
        INSTANCE = Untyped.new.freeze
      end
    end
  end
end
