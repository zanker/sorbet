# frozen_string_literal: true
# typed: strict

module T::Props
  module CustomType
    extend T::Sig
    extend T::Helpers

    abstract!

    include Kernel # for `is_a?`

    # Alias for backwards compatibility
    sig(:final) do
      params(
        value: BasicObject,
      )
      .returns(T::Boolean)
      .checked(:never)
    end
    def instance?(value)
      self.===(value)
    end

    # Alias for backwards compatibility
    sig(:final) do
      params(
        value: BasicObject,
      )
      .returns(T::Boolean)
      .checked(:never)
    end
    def valid?(value)
      instance?(value)
    end

    # Given an instance of this type, serialize that into a scalar type
    # supported by T::Props.
    #
    # @param [Object] instance
    # @return An instance of one of T::Configuration.scalar_types
    sig { abstract.params(instance: T.untyped).returns(T.untyped).checked(:never) }
    def serialize(instance); end

    # Given the serialized form of your type, this returns an instance
    # of that custom type representing that value.
    #
    # @param scalar One of T::Configuration.scalar_types
    # @return Object
    sig { abstract.params(scalar: T.untyped).returns(T.untyped).checked(:never) }
    def deserialize(scalar); end

    sig { override.params(_base: T::Module[T.anything]).void }
    def self.included(_base)
      super

      raise 'Please use "extend", not "include" to attach this module'
    end

    # Single copy of the class-hierarchy walk against the identity-keyed
    # scalar-type map. Callers probe `klass` itself inline (the overwhelmingly
    # common direct hit) and delegate only the superclass ancestry to here, so
    # `scalar_type?` and `valid_serialization?` share one walk rather than
    # duplicating it. Only reached for subclasses, so the call costs nothing on
    # the common direct-hit path.
    sig(:final) { params(klass: T.untyped, identity_types: T.untyped).returns(T::Boolean).checked(:never) }
    private_class_method def self.identity_scalar_type?(klass, identity_types)
      until klass.nil?
        return true if identity_types[klass]
        klass = klass.superclass
      end
      false
    end

    sig(:final) { params(val: T.untyped).returns(T::Boolean).checked(:never) }
    def self.scalar_type?(val)
      klass = val.class

      # Fast path for the (overwhelmingly common) default config: probe a
      # compare_by_identity Hash keyed by the classes themselves, skipping
      # both the `klass.name` call and the String hash/compare below. Probe
      # `klass` directly first so the common direct hit avoids both a `nil?`
      # check and the delegated call; fall back to the shared ancestry walk.
      if (identity_types = T::Configuration.scalar_types_by_identity)
        return true if identity_types[klass]
        return identity_scalar_type?(klass.superclass, identity_types)
      end

      # We don't need to check for val's included modules in
      # T::Configuration.scalar_types, because T::Configuration.scalar_types
      # are all classes.
      #
      # `name` rather than `to_s`: identical for real classes, but returns the
      # cached frozen string (Ruby 3.2+) where to_s allocates per call.
      # Anonymous classes yield nil, and `include?(nil)` is false (an
      # anonymous class can never be a registered scalar type).
      scalar_types = T::Configuration.scalar_types
      until klass.nil?
        return true if scalar_types.include?(klass.name)
        klass = klass.superclass
      end
      false
    end

    # We allow custom types to serialize to Arrays, so that we can
    # implement set-like fields that store a unique-array, but forbid
    # hashes; Custom hash types should be implemented via an emebdded
    # T::Struct (or a subclass like Chalk::ODM::Document) or via T.
    sig(:final) { params(val: Object).returns(T::Boolean).checked(:never) }
    def self.valid_serialization?(val)
      case val
      when Array
        # Hoist the `scalar_types_by_identity` lookup (method dispatch + memo
        # read) out of the per-element loop; `scalar_type?` would otherwise
        # re-run it for every element. Mirror `scalar_type?`'s structure:
        # probe each element's class directly, delegating only the ancestry
        # walk to the shared helper. Falls back to the per-element
        # `scalar_type?` call when the identity map isn't available (custom
        # `scalar_types=` config), matching `scalar_type?`'s own fallback.
        if (identity_types = T::Configuration.scalar_types_by_identity)
          val.each do |v|
            klass = v.class
            next if identity_types[klass]
            return false unless identity_scalar_type?(klass.superclass, identity_types)
          end
        else
          val.each do |v|
            return false unless scalar_type?(v)
          end
        end

        true
      else
        scalar_type?(val)
      end
    end

    sig(:final) do
      params(instance: Object)
      .returns(T.untyped)
      .checked(:never)
    end
    def self.checked_serialize(instance)
      val = T.cast(instance.class, T::Props::CustomType).serialize(instance)
      unless valid_serialization?(val)
        msg = "#{instance.class} did not serialize to a valid scalar type. It became a: #{val.class}"
        if val.is_a?(Hash)
          msg += "\nIf you want to store a structured Hash, consider using a T::Struct as your type."
        end
        raise TypeError.new(msg)
      end
      val
    end
  end
end
