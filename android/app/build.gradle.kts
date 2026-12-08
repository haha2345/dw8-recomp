plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

android {
    namespace = "com.dw8recomp"
    compileSdk = 34

    defaultConfig {
        applicationId = "com.dw8recomp"
        minSdk = 29
        targetSdk = 34
        versionCode = 1
        versionName = "0.1.0-rp6"

        // Retroid Pocket 6 (Snapdragon 8 Gen 2 / Adreno 740) is strictly arm64-v8a.
        ndk {
            abiFilters += listOf("arm64-v8a")
        }

        externalNativeBuild {
            cmake {
                abiFilters("arm64-v8a")
                arguments(
                    "-DANDROID_STL=c++_shared",
                    "-DANDROID_PLATFORM=android-29",
                    "-DDW8_ENABLE_DXVK_NATIVE=OFF",
                    "-DDW8_ENABLE_FAUDIO=OFF",
                    "-DDW8_LINK_LIFTED_ARCHIVE=ON"
                )
                cFlags("-O2", "-march=armv8.2-a+crypto+fp16")
                cppFlags("-O2", "-std=c++20", "-march=armv8.2-a+crypto+fp16")
            }
        }
    }

    buildTypes {
        release {
            isMinifyEnabled = false
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"),
                "proguard-rules.pro"
            )
        }
        debug {
            isDebuggable = true
            isJniDebuggable = true
        }
    }

    // CRITICAL for bylaws/libadrenotools:
    // libadrenotools installs hook libraries (libmain_hook.so, libhook_impl.so,
    // libfile_redirect_hook.so, libgsl_alloc_hook.so) into applicationInfo.nativeLibraryDir.
    // useLegacyPackaging = true ensures Android extracts all .so files from the APK into
    // nativeLibraryDir at install time instead of mmap'ing them directly from the APK.
    packaging {
        jniLibs {
            useLegacyPackaging = true
        }
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.22.1"
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    kotlinOptions {
        jvmTarget = "17"
    }
}

dependencies {
    implementation("androidx.core:core-ktx:1.13.1")
    implementation("androidx.appcompat:appcompat:1.7.0")
    implementation("androidx.documentfile:documentfile:1.0.1")
}
