# frozen_string_literal: true
# typed: true

module T::Types
  # Takes a hash of types. Validates each item in a hash using the type in the same position
  # in the list.
  class FixedHash < Base
    def initialize(types)
      @inner_types = types
    end

    def types
      @types ||= begin
        inner = @inner_types.transform_values { |v| T::Utils.coerce(v) }
        field_values = inner.values.freeze
        # When every field is a plain Simple (whose valid?/recursively_valid?
        # are both exactly `obj.is_a?(raw_type)`), precompute the fields' raw
        # modules so valid?/recursively_valid? can skip per-field dispatch.
        # instance_of? (the is_a? only narrows for static checking) so that
        # any Simple subclass overriding valid? would be excluded. Same
        # all-or-nothing snapshot approach as T::Types::Union.
        field_raws = []
        all_simple = field_values.all? do |type|
          type.is_a?(T::Types::Simple) && type.instance_of?(T::Types::Simple) &&
            field_raws << type.raw_type
        end
        @field_keys = inner.keys.freeze
        @field_values = field_values
        @field_raws = all_simple ? field_raws.freeze : false
        inner
      end
    end

    def build_type
      types
      nil
    end

    # overrides Base
    def name
      serialize_hash(types)
    end

    # overrides Base
    def recursively_valid?(obj)
      return false unless obj.is_a?(Hash)
      field_types = types
      field_keys = @field_keys
      n = field_keys.length
      i = 0
      if (field_raws = @field_raws)
        while i < n
          return false unless obj[field_keys[i]].is_a?(field_raws[i])
          i += 1
        end
      else
        field_values = @field_values
        while i < n
          return false unless field_values[i].recursively_valid?(obj[field_keys[i]])
          i += 1
        end
      end
      # Pigeonhole: more entries than declared keys guarantees an undeclared key.
      return false if obj.size > n
      obj.each_key do |key|
        return false unless field_types.key?(key)
      end
      true
    end

    # overrides Base
    def valid?(obj)
      return false unless obj.is_a?(Hash)
      field_types = types
      field_keys = @field_keys
      n = field_keys.length
      i = 0
      if (field_raws = @field_raws)
        while i < n
          return false unless obj[field_keys[i]].is_a?(field_raws[i])
          i += 1
        end
      else
        field_values = @field_values
        while i < n
          return false unless field_values[i].valid?(obj[field_keys[i]])
          i += 1
        end
      end
      # Pigeonhole: more entries than declared keys guarantees an undeclared key.
      return false if obj.size > n
      obj.each_key do |key|
        return false unless field_types.key?(key)
      end
      true
    end

    # overrides Base
    private def subtype_of_single?(other)
      case other
      when FixedHash
        # Using `subtype_of?` here instead of == would be unsound
        types == other.types
      when TypedHash
        # warning: covariant hashes

        key1, key2, *keys_rest = types.keys.map { |key| T::Utils.coerce(key.class) }
        key_type = if !key2.nil?
          T::Types::Union::Private::Pool.union_of_types(key1, key2, keys_rest)
        elsif key1.nil?
          T.untyped
        else
          key1
        end

        value1, value2, *values_rest = types.values
        value_type = if !value2.nil?
          T::Types::Union::Private::Pool.union_of_types(value1, value2, values_rest)
        elsif value1.nil?
          T.untyped
        else
          value1
        end

        T::Types::TypedHash.new(keys: key_type, values: value_type).subtype_of?(other)
      else
        false
      end
    end

    # This gives us better errors, e.g.:
    # `Expected {a: String}, got {a: TrueClass}`
    # instead of
    # `Expected {a: String}, got Hash`.
    #
    # overrides Base
    def describe_obj(obj)
      if obj.is_a?(Hash)
        "type #{serialize_hash(obj.transform_values(&:class))}"
      else
        super
      end
    end

    private

    def serialize_hash(hash)
      entries = hash.map do |(k, v)|
        if Symbol === k && ":#{k}" == k.inspect
          "#{k}: #{v}"
        else
          "#{k.inspect} => #{v}"
        end
      end

      "{#{entries.join(', ')}}"
    end
  end
end
