# frozen_string_literal: true
# typed: true

module T::Types
  # Takes a list of types. Validates that an object matches all of the types.
  class Intersection < Base
    def initialize(types)
      @inner_types = types
    end

    def types
      @types ||= begin
        flattened = @inner_types.flat_map do |type|
          type = T::Utils.resolve_alias(type)
          if type.is_a?(Intersection)
            # Simplify nested intersections (mostly so `name` returns a nicer value)
            type.types
          else
            T::Utils.coerce(type)
          end
        end.uniq
        # When every member is a plain Simple (whose valid? is exactly
        # `obj.is_a?(raw_type)`), precompute the members' raw modules so
        # valid?/recursively_valid? can skip per-member dispatch. instance_of?
        # (not is_a?) so that any Simple subclass overriding valid? would be
        # excluded. Note this snapshots the members at build time.
        member_modules = []
        all_simple = flattened.all? do |type|
          type.instance_of?(T::Types::Simple) &&
            member_modules << type.raw_type
        end
        @member_modules = all_simple ? member_modules.freeze : false
        flattened
      end
    end

    def build_type
      types
      nil
    end

    # overrides Base
    def name
      "T.all(#{types.map(&:name).compact.sort.join(', ')})"
    end

    # overrides Base
    def recursively_valid?(obj)
      member_modules = @member_modules
      if member_modules.nil?
        # Force the lazy types builder, which also computes @member_modules
        types
        member_modules = @member_modules
      end
      index = 0
      if member_modules
        # For an all-Simple intersection, recursively_valid? and valid? coincide
        # (Simple's recursively_valid? is exactly `obj.is_a?(raw_type)`).
        while index < member_modules.length
          return false unless obj.is_a?(member_modules[index])
          index += 1
        end
      else
        members = types
        while index < members.length
          return false unless members.fetch(index).recursively_valid?(obj)
          index += 1
        end
      end
      true
    end

    # overrides Base
    def valid?(obj)
      member_modules = @member_modules
      if member_modules.nil?
        # Force the lazy types builder, which also computes @member_modules
        types
        member_modules = @member_modules
      end
      index = 0
      if member_modules
        while index < member_modules.length
          return false unless obj.is_a?(member_modules[index])
          index += 1
        end
      else
        members = types
        while index < members.length
          return false unless members.fetch(index).valid?(obj)
          index += 1
        end
      end
      true
    end

    # overrides Base
    private def subtype_of_single?(other)
      raise "This should never be reached if you're going through `subtype_of?` (and you should be)"
    end

  end
end
