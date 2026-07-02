# frozen_string_literal: true
# https://jira.corp.stripe.com/browse/RUBYPLAT-1107
# typed: true

module T::Types
  # Takes a list of types. Validates each item in an array using the type in the same position
  # in the list.
  class FixedArray < Base
    def initialize(types)
      @inner_types = types
    end

    def types
      @types ||= begin
        inner = @inner_types.map { |type| T::Utils.coerce(type) }
        # When every element is a plain Simple (whose valid?/recursively_valid?
        # are both exactly `obj.is_a?(raw_type)`), precompute the elements' raw
        # modules so valid?/recursively_valid? can skip per-element dispatch.
        # instance_of? (not is_a?) so that any Simple subclass overriding
        # valid? would be excluded. Same all-or-nothing snapshot approach as
        # T::Types::Union and T::Types::FixedHash.
        element_raws = []
        all_simple = inner.all? do |type|
          type.instance_of?(T::Types::Simple) && element_raws << type.raw_type
        end
        @raw_types = all_simple ? element_raws.freeze : false
        inner
      end
    end

    def build_type
      types
      nil
    end

    # overrides Base
    def name
      "[#{types.join(', ')}]"
    end

    # overrides Base
    def recursively_valid?(obj)
      element_types = types
      length = element_types.length
      return false unless obj.is_a?(Array) && obj.length == length
      index = 0
      if (raw_types = @raw_types)
        while index < length
          return false unless obj[index].is_a?(raw_types[index])
          index += 1
        end
      else
        while index < length
          if !element_types.fetch(index).recursively_valid?(obj[index])
            return false
          end
          index += 1
        end
      end
      true
    end

    # overrides Base
    def valid?(obj)
      element_types = types
      length = element_types.length
      return false unless obj.is_a?(Array) && obj.length == length
      index = 0
      if (raw_types = @raw_types)
        while index < length
          return false unless obj[index].is_a?(raw_types[index])
          index += 1
        end
      else
        while index < length
          if !element_types.fetch(index).valid?(obj[index])
            return false
          end
          index += 1
        end
      end
      true
    end

    # overrides Base
    private def subtype_of_single?(other)
      case other
      when FixedArray
        # Properly speaking, covariance here is unsound since arrays
        # can be mutated, but sorbet implements covariant tuples for
        # ease of adoption.
        types.size == other.types.size && types.zip(other.types).all? do |t1, t2|
          t1.subtype_of?(t2)
        end
      when TypedArray
        # warning: covariant arrays

        value1, value2, *values_rest = types
        value_type = if !value2.nil?
          T::Types::Union::Private::Pool.union_of_types(value1, value2, values_rest)
        elsif value1.nil?
          T.untyped
        else
          value1
        end

        T::Types::TypedArray.new(value_type).subtype_of?(other)
      else
        false
      end
    end

    # This gives us better errors, e.g.:
    # "Expected [String, Symbol], got [String, String]"
    # instead of
    # "Expected [String, Symbol], got Array".
    #
    # overrides Base
    def describe_obj(obj)
      if obj.is_a?(Array)
        if obj.length == types.length
          item_classes = obj.map(&:class).join(', ')
          "type [#{item_classes}]"
        else
          "array of size #{obj.length}"
        end
      else
        super
      end
    end
  end
end
